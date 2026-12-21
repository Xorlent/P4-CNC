// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Channel.h"
#include "Driver/Console.h"
#include "Report.h"                 // report_gcode_modes
#include "Machine/MachineConfig.h"  // config
#include "RealtimeCmd.h"            // execute_realtime_command
#include "Limit.h"
#include "Logging.h"
#include "GcodeStorage.h"
#include "Job.h"
#include "Protocol.h"  // poll_task_drain_one_message()
#include <string_view>
#include <algorithm>


namespace {
    constexpr TickType_t message_queue_retry_ticks = 10;
    constexpr uint32_t   message_queue_max_retries = 25;

    bool enqueue_log_message(LogMessage& msg) {
        if (!message_queue) {
            return false;
        }

        for (uint32_t attempt = 0; attempt < message_queue_max_retries; ++attempt) {
            if (xQueueSend(message_queue, &msg, message_queue_retry_ticks)) {
                return true;
            }
            // If this is the polling task, it is also the drainer: blocking on
            // the queue it is supposed to empty would deadlock.  Ship one
            // queued message ourselves to make room, then retry immediately.
            if (poll_task_drain_one_message()) {
                if (xQueueSend(message_queue, &msg, 0)) {
                    return true;
                }
            }
        }

        return false;
    }
}

namespace {
    class QueueLock {
        SemaphoreHandle_t _sem;

    public:
        explicit QueueLock(SemaphoreHandle_t sem) : _sem(sem) { xSemaphoreTake(_sem, portMAX_DELAY); }
        ~QueueLock() { xSemaphoreGive(_sem); }
    };
}

Channel::Channel(const std::string& name, bool addCR) : _name(name), _linelen(0), _addCR(addCR) {}
Channel::Channel(const char* name, bool addCR) : _name(name), _linelen(0), _addCR(addCR) {}
Channel::Channel(const char* name, objnum_t num, bool addCR) : _name(name) {
    _name += std::to_string(num);
    _linelen = 0;
    _addCR   = addCR;
}

bool Channel::try_acquire_log_ref() {
    if (_closing.load(std::memory_order_acquire)) {
        return false;
    }

    _queued_log_refs.fetch_add(1, std::memory_order_acq_rel);
    if (_closing.load(std::memory_order_acquire)) {
        _queued_log_refs.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }

    return true;
}

void Channel::release_log_ref() {
    _queued_log_refs.fetch_sub(1, std::memory_order_acq_rel);
}

bool Channel::try_acquire_processing_ref() {
    if (_closing.load(std::memory_order_acquire)) {
        return false;
    }

    _processing_refs.fetch_add(1, std::memory_order_acq_rel);
    if (_closing.load(std::memory_order_acquire)) {
        _processing_refs.fetch_sub(1, std::memory_order_acq_rel);
        return false;
    }

    return true;
}

void Channel::release_processing_ref() {
    _processing_refs.fetch_sub(1, std::memory_order_acq_rel);
}

void Channel::begin_closing() {
    _closing.store(true, std::memory_order_release);
}

bool Channel::is_closing() const {
    return _closing.load(std::memory_order_acquire);
}

uint32_t Channel::pending_log_refs() const {
    return _queued_log_refs.load(std::memory_order_acquire);
}

uint32_t Channel::pending_processing_refs() const {
    return _processing_refs.load(std::memory_order_acquire);
}


void Channel::pause() {
    _paused.store(true, std::memory_order_release);
}

void Channel::resume() {
    _paused.store(false, std::memory_order_release);
}

void Channel::flushRx() {
    _linelen      = 0;
    _line_overflow = false;
    _lastWasCR    = false;
    {
        QueueLock lock(_queue_mutex);
        _queue.clear();
        _queue_at_line_start   = true;
        _queue_discarding      = false;
        _queue_overflow_logged = false;
        _queue_line_start      = 0;
        _queue_skip_lf         = false;
        _queue_head_seq        = 0;
        _queue_drops.clear();
    }
    // System-wide safety net, not the primary mechanism (see pollLine()'s
    // comment on _pending_ack for that): this channel's outstanding line, if
    // any, is moot after a reset -- whatever would have eventually acked it
    // is gone too. Called via allChannels.flushRx() from
    // protocol_do_soft_restart(), so any channel that somehow ended up
    // pending-ack-gated survives at most until the next reset regardless of
    // how it got that way.
    _pending_ack.store(false, std::memory_order_release);
}

// Enqueue one non-realtime byte.  Complete lines are bounded by _queue_limit.
// The line currently being received is additionally bounded to one maxLine
// worth of bytes; if it exceeds that, its partial prefix is removed from the
// queue and the rest is discarded through its delimiter.  This keeps a single
// endless line from growing the queue without bound without ever executing a
// truncated prefix.
void Channel::queue_mark_dropped() {
    // The marker belongs immediately after all bytes currently queued, i.e.
    // at the position the dropped line would have started.  Earlier complete
    // lines therefore keep their place in front of the error.
    uint64_t position = _queue_head_seq + _queue.size();
    if (!_queue_drops.empty() && _queue_drops.back().position == position) {
        if (_queue_drops.back().count != UINT32_MAX) {
            ++_queue_drops.back().count;
        }
        return;
    }
    // Distinct pending positions are bounded by the byte queue, but cap the
    // record list defensively.  If the cap is ever reached, merge into the
    // previous marker rather than allocating without bound; the error remains
    // ordered and still acknowledges the line.
    if (_queue_drops.size() >= _queue_drop_limit) {
        if (_queue_drops.back().count != UINT32_MAX) {
            ++_queue_drops.back().count;
        }
        return;
    }
    _queue_drops.push_back({ position, 1 });
}

void Channel::queue_push(uint8_t byte) {
    bool is_newline = byte == '\n' || byte == '\r';
    bool log_now    = false;
    bool dropped    = false;

    {
        QueueLock lock(_queue_mutex);

        // A dropped CRLF is one delimiter, not a CR-terminated line followed
        // by an empty LF line.
        if (_queue_skip_lf) {
            _queue_skip_lf = false;
            if (byte == '\n') {
                return;
            }
        }

        if (_queue_discarding) {
            if (is_newline) {
                _queue_discarding    = false;  // over-limit line consumed; re-check at the next one
                _queue_at_line_start = true;
                _queue_line_start    = _queue.size();
                _queue_skip_lf       = byte == '\r';
            }
        } else if (_queue_at_line_start) {
            if (_queue.size() >= _queue_limit) {
                // No room for another line.  A newline here is an empty line;
                // drop it and stay at a line boundary.  Otherwise discard the
                // whole incoming line through its newline.
                if (!is_newline) {
                    _queue_discarding    = true;
                    _queue_at_line_start = false;
                } else {
                    _queue_skip_lf = byte == '\r';
                }
                dropped                = true;
                log_now                = !_queue_overflow_logged;
                _queue_overflow_logged = true;
            } else {
                _queue_line_start    = _queue.size();
                _queue_at_line_start = false;
                _queue.push_back(byte);
                if (is_newline) {
                    _queue_at_line_start = true;
                    _queue_line_start    = _queue.size();
                }
            }
        } else if (_queue.size() - _queue_line_start >= static_cast<size_t>(maxLine)) {
            // The in-progress line is too long.  Remove its queued prefix and
            // discard the rest until the delimiter so it cannot be executed as
            // a shorter command.  If this byte is itself the delimiter, the
            // whole line is already accounted for; do not leave the queue
            // stuck in the discarding state waiting for a newline that has
            // already arrived.
            while (_queue.size() > _queue_line_start) {
                _queue.pop_back();
            }
            if (is_newline) {
                _queue_discarding    = false;
                _queue_at_line_start = true;
                _queue_line_start    = _queue.size();
                _queue_skip_lf       = byte == '\r';
            } else {
                _queue_discarding    = true;
                _queue_at_line_start = false;
            }
            dropped                = true;
            log_now                = !_queue_overflow_logged;
            _queue_overflow_logged = true;
        } else {
            _queue.push_back(byte);
            if (is_newline) {
                _queue_at_line_start = true;
                _queue_line_start    = _queue.size();
            }
        }

        if (dropped) {
            queue_mark_dropped();
        }
    }

    if (log_now) {
        log_debug("Input queue full on " << _name << "; dropping lines");
    }
}

size_t Channel::queued_bytes() const {
    QueueLock lock(_queue_mutex);
    return _queue.size();
}

bool Channel::try_pop_queued_byte(uint8_t& byte) {
    QueueLock lock(_queue_mutex);
    // Byte-oriented consumers (passthrough and timed reads) do not use the
    // command error protocol, so markers are skipped rather than blocking
    // their data path.
    while (!_queue_drops.empty() && _queue_drops.front().position == _queue_head_seq) {
        _queue_drops.pop_front();
    }
    if (_queue.empty()) {
        if (_queue_drops.empty()) {
            _queue_head_seq        = 0;
            _queue_line_start      = 0;
            _queue_overflow_logged = false;
        }
        return false;
    }
    byte = _queue.front();
    _queue.pop_front();
    ++_queue_head_seq;
    // The front byte is gone, so every remaining relative queue index moves
    // down by one.  If the current line's first byte has not been reached yet,
    // its start index must move with it; otherwise the next producer-side
    // size - _queue_line_start computation underflows and falsely drops a
    // line.  Once the line start reaches the front it stays at 0.
    if (_queue_line_start > 0) {
        --_queue_line_start;
    }
    if (_queue.empty()) {
        // No queued line remains to index.  Keep _queue_at_line_start and
        // _queue_discarding as the producer set them: the queue can drain
        // mid-line or mid-discard, and the producer still owns that framing.
        _queue_overflow_logged = false;
        _queue_line_start      = 0;
        if (_queue_drops.empty()) {
            _queue_head_seq = 0;
        }
    }
    return true;
}

bool Channel::try_pop_queue_event(uint8_t& byte, bool& dropped) {
    QueueLock lock(_queue_mutex);
    dropped = false;
    if (!_queue_drops.empty() && _queue_drops.front().position == _queue_head_seq) {
        if (_queue_drops.front().count > 1) {
            --_queue_drops.front().count;
        } else {
            _queue_drops.pop_front();
        }
        dropped = true;
        if (_queue.empty() && _queue_drops.empty()) {
            _queue_head_seq        = 0;
            _queue_line_start      = 0;
            _queue_overflow_logged = false;
        }
        return true;
    }
    if (_queue.empty()) {
        if (_queue_drops.empty()) {
            _queue_head_seq        = 0;
            _queue_line_start      = 0;
            _queue_overflow_logged = false;
        }
        return false;
    }
    byte = _queue.front();
    _queue.pop_front();
    ++_queue_head_seq;
    if (_queue_line_start > 0) {
        --_queue_line_start;
    }
    if (_queue.empty()) {
        _queue_overflow_logged = false;
        _queue_line_start      = 0;
        if (_queue_drops.empty()) {
            _queue_head_seq = 0;
        }
    }
    return true;
}

bool Channel::lineComplete(char* line, char ch) {
    // The objective here is to treat any of CR, LF, or CR-LF
    // as a single line ending.  When we see CR, we immediately
    // complete the line, setting a flag to say that the last
    // character was CR.  When we see LF, if the last character
    // was CR, we ignore the LF because the line has already
    // been completed, otherwise we complete the line.
    if (ch == '\n') {
        if (_lastWasCR) {
            _lastWasCR = false;
            return false;
        }
        // if (_discarding) {
        //     _linelen = 0;
        //     _discarding = false;
        //     return nullptr;
        // }

        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        return true;
    }
    _lastWasCR = ch == '\r';
    if (_lastWasCR) {
        // Return the complete line
        _line[_linelen] = '\0';
        strcpy(line, _line);
        _linelen = 0;
        return true;
    }
    if (ch == '\b') {
        // Simple editing for interactive input - backspace erases
        if (_linelen) {
            --_linelen;
        }
        return false;
    }
    if (_linelen < (Channel::maxLine - 1)) {
        _line[_linelen++] = ch;
    } else {
        // Mark the whole line invalid.  pollLine() will report an error when
        // the delimiter arrives instead of executing the truncated prefix.
        _line_overflow = true;
    }
    return false;
}

int32_t Channel::setReportInterval(int32_t ms) {
    _report_when_idle = ms < 0;
    uint32_t actual   = ms < 0 ? uint32_t(-int64_t(ms)) : uint32_t(ms);
    if (actual) {
        actual = std::clamp(actual, uint32_t(50), uint32_t(INT32_MAX));
    }
    _reportInterval = actual;
    _nextReportTime = int32_t(xTaskGetTickCount());
    _lastTool       = 255;  // Force GCodeState report
    return getReportInterval();
}
static bool motionState() {
    return state_is(State::Cycle) || state_is(State::Homing) || state_is(State::Jog);
}

void Channel::autoReportGCodeState() {
    // When moving, we suppress $G reports in which the only change is the motion mode
    // (e.g. G0/G1/G2/G3 changes) because rapid-fire motion mode changes are fairly common.
    // We would rather not issue a $G report after every GCode line.
    // Similarly, F and S values can change rapidly, especially in laser programs.
    // F and S values are also reported in ? status reports, so they will show up
    // at the chosen periodic rate there.
    if (motionState()) {
        // Force the compare to succeed if the only change is the motion mode
        _lastModal.motion = gc_state.modal.motion;
    }
    if (memcmp(&_lastModal, &gc_state.modal, sizeof(_lastModal)) || _lastTool != gc_state.selected_tool ||
        (!motionState() && (_lastSpindleSpeed != gc_state.spindle_speed || _lastFeedRate != gc_state.feed_rate))) {
        report_gcode_modes(*this);
        memcpy(&_lastModal, &gc_state.modal, sizeof(_lastModal));
        _lastTool         = gc_state.selected_tool;
        _lastSpindleSpeed = gc_state.spindle_speed;
        _lastFeedRate     = gc_state.feed_rate;
    }
}
void Channel::autoReport() {
    if (_reportInterval) {
        const char* stateName = state_name();
        if (_reportOvr || _reportWco || _reportState || _lastPinString != report_pin_string ||
            ((motionState() || _report_when_idle) && (int32_t(xTaskGetTickCount()) - _nextReportTime) >= 0) ||
            (_lastJobActive != Job::active())) {
            _reportState = false;
            if (_reportOvr) {
                report_ovr_counter = 0;
                _reportOvr         = false;
            }
            if (_reportWco) {
                report_wco_counter = 0;
                _reportWco         = false;
            }
            _lastPinString = report_pin_string;
            _lastJobActive = Job::active();

            _nextReportTime = xTaskGetTickCount() + _reportInterval;
            report_realtime_status(*this);
        }
        if (_reportNgc != CoordIndex::End) {
            report_ngc_coord(_reportNgc, *this);
            _reportNgc = CoordIndex::End;
        }
        autoReportGCodeState();
    }
}

std::map<int, InputPin*> Channel::_virtual_pins;

void Channel::pin_event(pinnum_t pinnum, bool active) {
    InputPin* input_pin = nullptr;
    if (auto it = _pins.find(pinnum); it != _pins.end()) {
        input_pin = it->second;
    } else if (auto it = _virtual_pins.find(pinnum); it != _virtual_pins.end()) {
        input_pin = it->second;
    }
    if (input_pin) {
        protocol_send_event(active ? &pinActiveEvent : &pinInactiveEvent, input_pin);
    } else {
        log_error("Unregistered event from channel pin " << (int)pinnum);
    }
}

void Channel::handleRealtimeCharacter(uint8_t ch) {
    uint32_t cmd = 0;

    if ((ch & 0xf8) == 0xf8) {
        // 0xf8-0xff are not valid UTF-8 byte but can appear under some
        // glitch conditions.
        return;
    }
    int res = _utf8.decode(ch, cmd);
    if (res == -1) {
        // This can be caused by line noise on an unpowered pendant
        log_debug("UTF8 decoding error " << to_hex(ch) << " " << to_hex(cmd));
        _active = false;
        return;
    }
    if (res == 0) {
        return;
    }
    // Otherwise res==1 and we have decoded a sequence so proceed

    _active = true;
    if (cmd == PinACK) {
        _ackwait = 0;
        return;
    }
    if (cmd == PinNAK) {
        log_verbose("NAK");
        _ackwait = -1;
        return;
    }
    if (cmd == PinRST) {
        _ackwait = -1;
        send_alarm(ExecAlarm::ExpanderReset);
        return;
    }
    if (cmd >= PinLowFirst && cmd < PinLowLast) {
        pin_event(cmd - PinLowFirst, false);
        return;
    }
    if (cmd >= PinHighFirst && cmd < PinHighLast) {
        pin_event(cmd - PinHighFirst, true);
        return;
    }
    execute_realtime_command(static_cast<Cmd>(cmd), *this);
}

void Channel::push(uint8_t byte) {
    if (is_realtime_command(byte)) {
        handleRealtimeCharacter(byte);
    } else {
        queue_push(byte);
    }
}
static int  _cnt = 10;
Error       Channel::pollLine(char* line) {
    // A paused channel is being read directly by the passthrough loop. No
    // line is available here, and returning Error::Ok would make callers
    // treat an unwritten buffer (or a null buffer during realtime polling)
    // as a completed command. See finding B14.
    if (_paused.load(std::memory_order_acquire)) {
        return Error::NoData;
    }
    // While the line most recently returned is still awaiting ack() (see
    // _pending_ack's declaration), behave as though called with line ==
    // nullptr regardless of what the caller actually passed: realtime
    // characters still work below, but no new line is completed -- other
    // bytes queue in _queue instead, to be consumed once the ack arrives and
    // this channel is polled with a real buffer again.
    char* effective_line = _pending_ack.load(std::memory_order_acquire) ? nullptr : line;

    handle();
    while (1) {
        if (_cnt) {
            --_cnt;
        }
        int32_t ch      = -1;
        uint8_t queued  = 0;
        bool    dropped = false;
        if (effective_line && try_pop_queue_event(queued, dropped)) {
            if (dropped) {
                // The marker is tied to the dropped line's position.  Earlier
                // lines have already been delivered; discard only the partial
                // line belonging to this marker and report one error.  The
                // discarded line's suffix was swallowed through its delimiter,
                // so no later byte can execute as an independent command.
                _linelen       = 0;
                _line_overflow = false;
                _lastWasCR     = false;
                return Error::LineLengthExceeded;
            }
            ch = queued;
        } else {
            ch = read();
            if (ch < 0) {
                break;
            }
        }
        _active = true;
        if (realtimeOkay(ch) && is_realtime_command(ch)) {
            handleRealtimeCharacter((uint8_t)ch);
            continue;
        }
        if (!effective_line) {
            queue_push((uint8_t)ch);
            continue;
        }
        // Fall through if line is non-null and it is not a realtime character

        if (_cnt) {
            --_cnt;
        }

        if (lineComplete(effective_line, ch)) {
            if (_line_overflow) {
                _line_overflow = false;
                return Error::LineLengthExceeded;
            }
            _pending_ack.store(true, std::memory_order_release);
            return Error::Ok;
        }
    }
    if (_active) {
        autoReport();
    }
    return Error::NoData;
}

void Channel::out(const char* s, const char* tag) {
    sendLine(MsgLevelNone, s);
}

void Channel::out(const std::string& s, const char* tag) {
    sendLine(MsgLevelNone, s);
}

void Channel::out_acked(const std::string& s, const char* tag) {
    out(s, tag);
}

void Channel::ready() {}

void Channel::registerEvent(pinnum_t pinnum, InputPin* obj) {
    _pins[pinnum] = obj;
}

void Channel::registerVirtualPin(pinnum_t pinnum, InputPin* obj) {
    _virtual_pins[pinnum] = obj;
}

void Channel::ack(Error status) {
    _pending_ack.store(false, std::memory_order_release);
    if (status == Error::Ok) {
        sendLine(MsgLevelNone, "ok");
        return;
    }
    // With verbose errors, the message text is displayed instead of the number.
    // Grbl 0.9 used to display the text, while Grbl 1.1 switched to the number.
    // Many senders support both formats.
    {
        LogStream msg(*this, "error:");
        msg << static_cast<int>(status);
    }
    if (config->_verboseErrors) {
        log_error_to(*this, errorString(status));
    }
}

void Channel::print_msg(MsgLevel level, const char* msg) {
    if (_message_level >= level) {
        write(msg);
        write("\n");
    }
}

// This overload is used primarily with fixed string
// values.  It sends a pointer to the string whose
// memory does not need to be reclaimed later.
// This is the most efficient form, but it only works
// with fixed messages.
void Channel::sendLine(MsgLevel level, const char* line) {
    if (outputTask && try_acquire_log_ref()) {
        LogMessage msg { this, (void*)line, level, false };
        if (!enqueue_log_message(msg)) {
            release_log_ref();
        }
    } else {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line);
        }
    }
}

// This overload is used primarily with log_*() where
// a std::string is dynamically allocated with "new",
// and then extended to construct the message.  Its
// pointer is sent to the output task, which sends
// the message to the output channel and then "delete"s
// the pointer to reclaim the memory.
// This form has intermediate efficiency, as the string
// is allocated once and freed once.
void Channel::sendLine(MsgLevel level, const std::string* line) {
    if (outputTask && try_acquire_log_ref()) {
        LogMessage msg { this, (void*)line, level, true };
        if (!enqueue_log_message(msg)) {
            release_log_ref();
            delete line;
        }
    } else {
        if (!_closing.load(std::memory_order_acquire)) {
            print_msg(level, line->c_str());
        }
        delete line;
    }
}

// This overload is used for many miscellaneous messages
// where the std::string is allocated in a code block and
// then extended with various information.  This send_line()
// copies that string to a newly allocated one and sends that
// via the std::string* version of send_line().  The original
// string is freed by the caller sometime after send_line()
// returns, while the new string is freed by the output task
// after the message is forwarded to the output channel.
// This is the least efficient form, requiring two strings
// to be allocated and freed, with an intermediate copy.
// It is used only rarely.
void Channel::sendLine(MsgLevel level, const std::string& line) {
    if (outputTask) {
        sendLine(level, new std::string(line));
    } else {
        print_msg(level, line.c_str());
    }
}

bool Channel::is_visible(const std::string& stem, std::string extension, bool isdir) {
    if (stem.length() && stem[0] == '.') {
        // Exclude hidden files and directories
        return false;
    }
    if (stem == "System Volume Information") {
        // Exclude a common USB storage metadata subdirectory
        return false;
    }
    if (isdir) {
        return true;
    }

    // Convert extension to canonical lower case format
    return GcodeStorage::isGCodeExtension(extension);
}

void Channel::writeUTF8(uint32_t code) {
    auto v = _utf8.encode(code);
    for (auto const& b : v) {
        write(b);
    }
}
