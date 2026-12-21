// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "PsramJob.h"

#include "Config.h"
#include "InputFile.h"
#include "Logging.h"
#include "NutsBolts.h"  // formatFloat()
#include "Planner.h"    // plan_get_current_block()
#include "Protocol.h"   // protocol_send_event(), feedHoldEvent
#include "SHA256.h"
#include "System.h"     // inMotionState(), sys.step_control
#include "Platform.h"   // xTaskCreateAffinitySet()
#include "Report.h"     // notifyf()
#include "Driver/watchdog.h"
#if MAX_N_USB_MSC
#    include "Driver/usb_msc.h"
#endif

#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <memory>
#include <utility>

PsramJobPool psramJobPool;

const char* psramFeederPhaseName(FeederPhase phase) {
    switch (phase) {
        case FeederPhase::None:
            return "None";
        case FeederPhase::Waiting:
            return "Waiting";
        case FeederPhase::Filling:
            return "Filling";
        case FeederPhase::Done:
            return "Done";
        case FeederPhase::Faulted:
            return "Faulted";
        case FeederPhase::Cancelled:
            return "Cancelled";
        case FeederPhase::Draining:
            return "Draining";
        case FeederPhase::Exited:
            return "Exited";
        case FeederPhase::StoragePaused:
            return "StoragePaused";
        case FeederPhase::Verifying:
            return "Verifying";
        case FeederPhase::StorageReady:
            return "StorageReady";
    }
    return "?";
}

const char* psramStorageStateName(StoragePauseState state) {
    switch (state) {
        case StoragePauseState::None:
            return "None";
        case StoragePauseState::Paused:
            return "Paused";
        case StoragePauseState::Verifying:
            return "Verifying";
        case StoragePauseState::Ready:
            return "Ready";
        case StoragePauseState::Mismatch:
            return "Mismatch";
    }
    return "?";
}

void PsramJobPool::init() {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_initialized) {
        return;
    }
    _initialized = true;

    constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    _psramTotal            = heap_caps_get_total_size(caps);
    _psramFreeBoot         = heap_caps_get_free_size(caps);
    _psramLargestBoot      = heap_caps_get_largest_free_block(caps);

    _targetBytes = _psramFreeBoot > HEADROOM_BYTES ? _psramFreeBoot - HEADROOM_BYTES : 0;
    if (_targetBytes >= CHUNK_SIZE) {
        size_t maxChunks = _targetBytes / CHUNK_SIZE;
        try {
            _freeChunks.reserve(maxChunks);
        } catch (...) {
            maxChunks = 0;
        }
        for (size_t i = 0; i < maxChunks; ++i) {
            void* p = heap_caps_malloc(CHUNK_SIZE, caps);
            if (!p) {
                break;
            }
            _freeChunks.push_back(static_cast<uint8_t*>(p));
        }
    }

    _reservedChunks = _freeChunks.size();
    _reservedBytes  = _reservedChunks * CHUNK_SIZE;

    log_info("PSRAM job pool: max=" << _reservedBytes << " bytes (" << _reservedChunks << " x " << CHUNK_SIZE
                                    << "), boot_free=" << _psramFreeBoot << ", boot_largest=" << _psramLargestBoot
                                    << ", headroom=" << HEADROOM_BYTES);
}

PsramJobPool::Stats PsramJobPool::stats() {
    std::lock_guard<std::mutex> lock(_mutex);
    Stats s;
    s.initialized        = _initialized;
    s.psram_total        = _psramTotal;
    s.psram_free_boot    = _psramFreeBoot;
    s.psram_largest_boot = _psramLargestBoot;
    s.target_bytes       = _targetBytes;
    s.reserved_chunks    = _reservedChunks;
    s.reserved_bytes     = _reservedBytes;
    s.max_job_bytes      = _reservedBytes;
    s.free_chunks        = _freeChunks.size();
    s.free_bytes         = s.free_chunks * CHUNK_SIZE;
    s.active_chunks      = _reservedChunks - s.free_chunks;
    s.active_bytes       = s.active_chunks * CHUNK_SIZE;
    s.staged_jobs        = _stagedJobs;
    s.stage_failures     = _stageFailures;
    s.staged_bytes       = _stagedBytes;
    s.streaming_jobs     = _streamingJobs;
    s.underruns          = _underruns;
    s.streamed_bytes     = _streamedBytes;
    s.feeder_active      = _feederActive;
    s.feeder_phase       = _feederPhase;
    s.feeder_starts      = _feederStarts;
    s.feeder_exits       = _feederExits;
    s.feeder_done        = _feederDone;
    s.feeder_faulted     = _feederFaulted;
    s.feeder_cancelled   = _feederCancelled;
    s.busy_rejects       = _busyRejects;
    s.storage_state      = _storageState;
    s.storage_resume_ready = _storageResumeReady;
    s.storage_pauses     = _storagePauses;
    s.storage_resumes    = _storageResumes;
    s.storage_verifications = _storageVerifications;
    s.storage_verify_failures = _storageVerifyFailures;
    return s;
}

size_t PsramJobPool::availableBytes() {
    std::lock_guard<std::mutex> lock(_mutex);
    return _freeChunks.size() * CHUNK_SIZE;
}

size_t PsramJobPool::stagingMaxChunks() {
    std::lock_guard<std::mutex> lock(_mutex);
    size_t chunks = _freeChunks.size();
    return chunks;
}

uint8_t* PsramJobPool::acquireChunk() {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_freeChunks.empty()) {
        return nullptr;
    }
    uint8_t* chunk = _freeChunks.back();
    _freeChunks.pop_back();
    return chunk;
}

void PsramJobPool::releaseChunk(uint8_t* chunk) {
    if (!chunk) {
        return;
    }
    std::lock_guard<std::mutex> lock(_mutex);
    _freeChunks.push_back(chunk);
}

void PsramJobPool::releaseChunks(std::vector<uint8_t*>& chunks) {
    if (chunks.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(_mutex);
    for (uint8_t* chunk : chunks) {
        if (chunk) {
            _freeChunks.push_back(chunk);
        }
    }
    chunks.clear();
}

void PsramJobPool::noteStageSuccess(size_t bytes) {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_stagedJobs;
    _stagedBytes += bytes;
}

void PsramJobPool::noteStageFailure() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_stageFailures;
}

void PsramJobPool::noteStreamStart() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_streamingJobs;
}

void PsramJobPool::noteStreamedBytes(size_t bytes) {
    std::lock_guard<std::mutex> lock(_mutex);
    _streamedBytes += bytes;
}

void PsramJobPool::noteUnderrun() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_underruns;
}

bool PsramJobPool::feederActive() {
    std::lock_guard<std::mutex> lock(_mutex);
    return _feederActive;
}

FeederPhase PsramJobPool::feederPhase() {
    std::lock_guard<std::mutex> lock(_mutex);
    return _feederPhase;
}

void PsramJobPool::noteFeederStart() {
    std::lock_guard<std::mutex> lock(_mutex);
    _feederActive = true;
    _feederPhase  = FeederPhase::Waiting;
    ++_feederStarts;
}

void PsramJobPool::noteFeederPhase(FeederPhase phase) {
    std::lock_guard<std::mutex> lock(_mutex);
    _feederPhase = phase;
}

void PsramJobPool::noteFeederOutcome(FeederPhase outcome) {
    std::lock_guard<std::mutex> lock(_mutex);
    _feederPhase = outcome;
    switch (outcome) {
        case FeederPhase::Done:
            ++_feederDone;
            break;
        case FeederPhase::Faulted:
            ++_feederFaulted;
            break;
        case FeederPhase::Cancelled:
            ++_feederCancelled;
            break;
        default:
            break;
    }
}

void PsramJobPool::noteFeederExit() {
    std::lock_guard<std::mutex> lock(_mutex);
    _feederActive = false;
    _feederPhase  = FeederPhase::Exited;
    ++_feederExits;
}

void PsramJobPool::noteBusyReject() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_busyRejects;
}

void PsramJobPool::noteStoragePause() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_storagePauses;
    _storageState       = StoragePauseState::Paused;
    _storageResumeReady = false;
}

void PsramJobPool::noteStorageResume() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_storageResumes;
    _storageState       = StoragePauseState::None;
    _storageResumeReady = false;
}

void PsramJobPool::noteStorageVerified() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_storageVerifications;
    _storageState = StoragePauseState::Ready;
}

void PsramJobPool::noteStorageVerifyFailure() {
    std::lock_guard<std::mutex> lock(_mutex);
    ++_storageVerifyFailures;
    _storageState       = StoragePauseState::Mismatch;
    _storageResumeReady = false;
}

void PsramJobPool::noteStorageState(StoragePauseState state) {
    std::lock_guard<std::mutex> lock(_mutex);
    _storageState = state;
    if (state != StoragePauseState::Ready) {
        _storageResumeReady = false;
    }
}

void PsramJobPool::noteStorageResumeReady(bool ready) {
    std::lock_guard<std::mutex> lock(_mutex);
    _storageResumeReady = ready;
}


PsramJobBuffer::PsramJobBuffer(PsramJobBuffer&& other) noexcept : _chunks(std::move(other._chunks)), _size(other._size) {
    other._chunks.clear();
    other._size = 0;
}

PsramJobBuffer& PsramJobBuffer::operator=(PsramJobBuffer&& other) noexcept {
    if (this != &other) {
        release();
        _chunks = std::move(other._chunks);
        _size   = other._size;
        other._chunks.clear();
        other._size = 0;
    }
    return *this;
}

PsramJobBuffer::~PsramJobBuffer() {
    release();
}

void PsramJobBuffer::release() {
    if (!_chunks.empty()) {
        psramJobPool.releaseChunks(_chunks);
    }
    _size = 0;
}

bool PsramJobBuffer::reserveChunks(size_t count) {
    try {
        _chunks.reserve(count);
        return true;
    } catch (...) {
        return false;
    }
}

bool PsramJobBuffer::acquireChunk() {
    uint8_t* chunk = psramJobPool.acquireChunk();
    if (!chunk) {
        return false;
    }
    try {
        _chunks.push_back(chunk);
    } catch (...) {
        psramJobPool.releaseChunk(chunk);
        return false;
    }
    return true;
}

void PsramJobBuffer::dropLastChunk() {
    if (_chunks.empty()) {
        return;
    }
    uint8_t* chunk = _chunks.back();
    _chunks.pop_back();
    psramJobPool.releaseChunk(chunk);
}

uint8_t* PsramJobBuffer::lastChunk() {
    return _chunks.empty() ? nullptr : _chunks.back();
}

uint8_t* PsramJobBuffer::chunkForWrite(size_t index) {
    return index < _chunks.size() ? _chunks[index] : nullptr;
}

const uint8_t* PsramJobBuffer::chunk(size_t index) const {
    return index < _chunks.size() ? _chunks[index] : nullptr;
}

enum class StreamChunkStatus : uint8_t { Ok, NoData, Done, Error };

// Shared between the stream state and the feeder task so the feeder can wait
// for the job channel to release the consumer before closing/deleting the
// source.  Keeping this separate from PsramStreamState lets the feeder drop
// its reference to the state (and thus its PSRAM buffer chunks) at job end
// while still retaining the source and its SDMountState until motion is idle.
// It also carries the storage-loss pause state, which the protocol task reads
// to gate Cycle Start until a reinserted USB file has been verified.
struct PsramStreamControl {
    std::atomic<bool>              consumerReleased{false};
    std::atomic<StoragePauseState> storageState{StoragePauseState::None};
    std::atomic<bool>              resumeReady{false};
};

static bool streamHostPresent() {
#if MAX_N_USB_MSC
    return usb_msc_host_present();
#else
    return true;
#endif
}

static std::string hashToHex(const uint8_t hash[32]) {
    static const char hex[] = "0123456789ABCDEF";
    std::string       out;
    out.reserve(64);
    for (int i = 0; i < 32; ++i) {
        out.push_back(hex[hash[i] >> 4]);
        out.push_back(hex[hash[i] & 0x0f]);
    }
    return out;
}

class PsramStreamState {
public:
    PsramJobBuffer        _buffer;
    InputFile*            _source        = nullptr;
    std::shared_ptr<PsramStreamControl> _control;
    std::string           _path;
    bool                  _sourceIsSD    = false;
    uint8_t               _fileHash[32]  = {};
    bool                  _hasFileHash   = false;
    size_t                _fileSize      = 0;
    size_t                _prefilled     = 0;
    size_t                _readOffset    = 0;  // next absolute source offset the feeder needs
    std::atomic<bool>     _feederError{false};
    std::atomic<bool>     _cancelled{false};
    portMUX_TYPE          _mux           = portMUX_INITIALIZER_UNLOCKED;
    size_t                _head          = 0;
    size_t                _tail          = 0;
    size_t                _readyCount    = 0;
    size_t                _chunkCount    = 0;
    std::atomic<bool>     _producerDone{false};
    std::vector<uint32_t> _lens;
    SemaphoreHandle_t     _chunkFreedSem = nullptr;

    ~PsramStreamState() {
        if (_source) {
            delete _source;
            _source = nullptr;
        }
        if (_chunkFreedSem) {
            vSemaphoreDelete(_chunkFreedSem);
            _chunkFreedSem = nullptr;
        }
    }

    bool valid() const {
        return _control != nullptr && _chunkFreedSem != nullptr && _buffer.chunkCount() > 0 && _lens.size() == _buffer.chunkCount();
    }

    size_t fileSize() const { return _fileSize; }

    bool producerDone() const { return _producerDone.load(std::memory_order_acquire); }

    bool storagePaused() const {
        return _control && _control->storageState.load(std::memory_order_acquire) != StoragePauseState::None;
    }

    bool storageNeedsRecovery() const {
        if (!_control) {
            return false;
        }
        auto state = _control->storageState.load(std::memory_order_acquire);
        return state == StoragePauseState::Paused || state == StoragePauseState::Verifying || state == StoragePauseState::Mismatch;
    }

    void cancel() {
        _cancelled.store(true, std::memory_order_release);
        if (_chunkFreedSem) {
            xSemaphoreGive(_chunkFreedSem);
        }
    }

    void releaseConsumer() {
        if (_control) {
            _control->consumerReleased.store(true, std::memory_order_release);
        }
    }

    bool hasError() const { return _feederError.load(std::memory_order_acquire); }

    StreamChunkStatus acquireChunk(const uint8_t*& ptr, uint32_t& len) {
        if (_feederError.load(std::memory_order_acquire) || _cancelled.load(std::memory_order_acquire)) {
            return StreamChunkStatus::Error;
        }
        portENTER_CRITICAL(&_mux);
        if (_readyCount > 0) {
            ptr = _buffer.chunk(_head);
            len = _lens[_head];
            portEXIT_CRITICAL(&_mux);
            return StreamChunkStatus::Ok;
        }
        bool done = _producerDone.load(std::memory_order_acquire);
        bool err  = _feederError.load(std::memory_order_acquire);
        portEXIT_CRITICAL(&_mux);
        if (err) {
            return StreamChunkStatus::Error;
        }
        if (done) {
            return StreamChunkStatus::Done;
        }
        return StreamChunkStatus::NoData;
    }

    void releaseChunk() {
        portENTER_CRITICAL(&_mux);
        if (_readyCount > 0) {
            _head = (_head + 1) % _chunkCount;
            --_readyCount;
        }
        portEXIT_CRITICAL(&_mux);
        if (_chunkFreedSem) {
            xSemaphoreGive(_chunkFreedSem);
        }
    }
};

static std::mutex                  g_activeStreamMutex;
static std::weak_ptr<PsramStreamState> g_activeStream;

static std::shared_ptr<PsramStreamState> activeStream() {
    std::lock_guard<std::mutex> lock(g_activeStreamMutex);
    return g_activeStream.lock();
}

static void registerActiveStream(const std::shared_ptr<PsramStreamState>& state) {
    std::lock_guard<std::mutex> lock(g_activeStreamMutex);
    g_activeStream = state;
}

static void clearActiveStream(PsramStreamState* state) {
    std::lock_guard<std::mutex> lock(g_activeStreamMutex);
    auto current = g_activeStream.lock();
    if (!current || current.get() == state) {
        g_activeStream.reset();
    }
}

namespace {
    struct FeederArg {
        std::shared_ptr<PsramStreamState> state;
    };

    enum class FeederOutcome : uint8_t { Done, Faulted, Cancelled };

    bool storageNeedsRecovery(const PsramStreamState& st) {
        return st.storageNeedsRecovery();
    }

    bool requestStoragePause(std::shared_ptr<PsramStreamState> st, const char* reason) {
        if (!st || !st->_control) {
            return false;
        }
        auto control = st->_control;
        StoragePauseState expected = control->storageState.load(std::memory_order_acquire);
        for (;;) {
            if (expected == StoragePauseState::Paused || expected == StoragePauseState::Verifying ||
                expected == StoragePauseState::Mismatch) {
                return false;
            }
            if (expected != StoragePauseState::None && expected != StoragePauseState::Ready) {
                return false;
            }
            if (control->storageState.compare_exchange_weak(expected, StoragePauseState::Paused, std::memory_order_acq_rel)) {
                break;
            }
        }
        control->resumeReady.store(false, std::memory_order_release);
        psramJobPool.noteStoragePause();
        log_error("USB storage lost during streaming job (" << reason << "); pausing job in Hold");
        protocol_send_event(&feedHoldEvent);
        return true;
    }

    bool holdReadyForSourceCleanup() {
        return state_is(State::Hold) && sys.suspend().bit.holdComplete && !inMotionState() && !sys.step_control.executeHold &&
               !sys.step_control.executeSysMotion;
    }

    bool waitForHoldComplete(const std::shared_ptr<PsramStreamState>& st) {
        while (!st->_cancelled.load(std::memory_order_acquire)) {
            if (holdReadyForSourceCleanup()) {
                return true;
            }
            if (state_is(State::Alarm) || state_is(State::ConfigAlarm) || state_is(State::Critical)) {
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        return false;
    }

    void updateResumeReady(const std::shared_ptr<PsramStreamState>& st) {
        if (!st || !st->_control) {
            return;
        }
        auto control = st->_control;
        if (control->storageState.load(std::memory_order_acquire) != StoragePauseState::Ready) {
            return;
        }
        if (control->resumeReady.load(std::memory_order_acquire)) {
            return;
        }
        bool available = false;
        portENTER_CRITICAL(&st->_mux);
        available = st->_readyCount > 0 || st->_producerDone.load(std::memory_order_acquire);
        portEXIT_CRITICAL(&st->_mux);
        if (available && !control->resumeReady.exchange(true, std::memory_order_acq_rel)) {
            psramJobPool.noteStorageResumeReady(true);
            log_info("USB G-code file verified (SHA-256 " << hashToHex(st->_fileHash) << "); ready to resume with Cycle Start");
        }
    }

    bool hashForResume(InputFile* src, uint8_t out[32], const std::shared_ptr<PsramStreamState>& st) {
        SHA256_CTX ctx;
        sha256_init(&ctx);
        uint8_t buf[2048];
        for (;;) {
            if (st->_cancelled.load(std::memory_order_acquire) || !streamHostPresent()) {
                return false;
            }
            int n = src->read(reinterpret_cast<char*>(buf), sizeof(buf));
            if (n < 0 || src->read_failed()) {
                return false;
            }
            if (n == 0) {
                break;
            }
            sha256_update(&ctx, buf, n);
            feed_watchdog();
        }
        sha256_final(&ctx, out);
        return true;
    }

    bool recoverStorage(std::shared_ptr<PsramStreamState> st) {
        auto control = st->_control;
        psramJobPool.noteFeederPhase(FeederPhase::StoragePaused);
        if (!waitForHoldComplete(st)) {
            return false;
        }
        log_info("USB storage pause: Hold complete; releasing USB source");

        // Motion is now stopped in Hold.  Release the dead USB source/mount so
        // the same path can be freshly mounted and verified after reinsertion.
        if (st->_source) {
            delete st->_source;
            st->_source = nullptr;
        }
        log_info("USB storage pause: source released; waiting for USB drive");

        bool hostCycleSeen = !streamHostPresent();
        auto failMismatch   = [&](const char* reason) {
            control->resumeReady.store(false, std::memory_order_release);
            control->storageState.store(StoragePauseState::Mismatch, std::memory_order_release);
            psramJobPool.noteStorageVerifyFailure();
            psramJobPool.noteFeederPhase(FeederPhase::StoragePaused);
            log_error("USB G-code resume blocked: " << reason);
            hostCycleSeen = false;
        };

        while (!st->_cancelled.load(std::memory_order_acquire)) {
            if (!streamHostPresent()) {
                hostCycleSeen = true;
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (control->storageState.load(std::memory_order_acquire) == StoragePauseState::Mismatch) {
                if (!hostCycleSeen) {
                    vTaskDelay(pdMS_TO_TICKS(100));
                    continue;
                }
                hostCycleSeen = false;
            }
            log_info("USB storage pause: host present; verifying " << st->_path);
            control->storageState.store(StoragePauseState::Verifying, std::memory_order_release);
            psramJobPool.noteStorageState(StoragePauseState::Verifying);
            psramJobPool.noteFeederPhase(FeederPhase::Verifying);

            InputFile* src = nullptr;
            try {
                src = new InputFile(SDVolume, st->_path.c_str());
            } catch (...) {
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (src->size() != st->_fileSize) {
                delete src;
                failMismatch("file size changed");
                continue;
            }
            uint8_t digest[32];
            if (!hashForResume(src, digest, st)) {
                delete src;
                if (st->_cancelled.load(std::memory_order_acquire)) {
                    return false;
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            bool match = st->_hasFileHash && memcmp(digest, st->_fileHash, 32) == 0;
            if (!match) {
                delete src;
                failMismatch("SHA-256 mismatch");
                continue;
            }
            src->set_position(st->_readOffset);
            if (src->position() != st->_readOffset) {
                delete src;
                failMismatch("cannot seek to resume offset");
                continue;
            }
            st->_source = src;
            psramJobPool.noteStorageVerified();
            control->storageState.store(StoragePauseState::Ready, std::memory_order_release);
            psramJobPool.noteFeederPhase(FeederPhase::StorageReady);
            updateResumeReady(st);
            return true;
        }
        return false;
    }

    bool readSourceChunk(std::shared_ptr<PsramStreamState> st, uint8_t* dst, size_t want) {
        size_t got        = 0;
        bool   readFailed = false;
        while (got < want) {
            if (st->_cancelled.load(std::memory_order_acquire) || storageNeedsRecovery(*st)) {
                break;
            }
            if (st->_sourceIsSD && !streamHostPresent()) {
                requestStoragePause(st, "USB storage removed");
                break;
            }
            int n = st->_source ? st->_source->read(reinterpret_cast<char*>(dst + got), want - got) : -1;
            if (n <= 0 || !st->_source || st->_source->read_failed()) {
                readFailed = true;
                break;
            }
            got += static_cast<size_t>(n);
            feed_watchdog();
        }
        if (st->_cancelled.load(std::memory_order_acquire) || storageNeedsRecovery(*st)) {
            return false;
        }
        if (readFailed || got != want) {
            if (st->_sourceIsSD && !streamHostPresent()) {
                requestStoragePause(st, "USB read failed");
                return false;
            }
            st->_feederError.store(true, std::memory_order_release);
            return false;
        }
        return true;
    }

    FeederOutcome runFeeder(std::shared_ptr<PsramStreamState> st) {
        for (;;) {
            if (st->_cancelled.load(std::memory_order_acquire)) {
                psramJobPool.noteFeederOutcome(FeederPhase::Cancelled);
                return FeederOutcome::Cancelled;
            }
            if (storageNeedsRecovery(*st)) {
                log_info("PSRAM feeder entering storage recovery");
                if (!recoverStorage(st)) {
                    psramJobPool.noteFeederOutcome(FeederPhase::Cancelled);
                    return FeederOutcome::Cancelled;
                }
                log_info("PSRAM feeder leaving storage recovery");
                continue;
            }
            if (st->_readOffset >= st->_fileSize) {
                portENTER_CRITICAL(&st->_mux);
                st->_producerDone.store(true, std::memory_order_release);
                portEXIT_CRITICAL(&st->_mux);
                psramJobPool.noteFeederOutcome(FeederPhase::Done);
                return FeederOutcome::Done;
            }
            if (st->_cancelled.load(std::memory_order_acquire)) {
                psramJobPool.noteFeederOutcome(FeederPhase::Cancelled);
                return FeederOutcome::Cancelled;
            }
            psramJobPool.noteFeederPhase(FeederPhase::Waiting);
            size_t slot    = 0;
            bool   hasSlot = false;
            for (;;) {
                if (st->_cancelled.load(std::memory_order_acquire) || storageNeedsRecovery(*st)) {
                    break;
                }
                portENTER_CRITICAL(&st->_mux);
                if (st->_readyCount < st->_chunkCount) {
                    slot    = st->_tail;
                    hasSlot = true;
                }
                portEXIT_CRITICAL(&st->_mux);
                if (hasSlot) {
                    break;
                }
                xSemaphoreTake(st->_chunkFreedSem, pdMS_TO_TICKS(100));
            }
            if (st->_cancelled.load(std::memory_order_acquire)) {
                psramJobPool.noteFeederOutcome(FeederPhase::Cancelled);
                return FeederOutcome::Cancelled;
            }
            if (!hasSlot) {
                continue;  // storage recovery requested
            }
            uint8_t* dst = st->_buffer.chunkForWrite(slot);
            if (!dst) {
                st->_feederError.store(true, std::memory_order_release);
                psramJobPool.noteFeederOutcome(FeederPhase::Faulted);
                return FeederOutcome::Faulted;
            }
            psramJobPool.noteFeederPhase(FeederPhase::Filling);
            if (st->_sourceIsSD && !streamHostPresent()) {
                requestStoragePause(st, "USB storage removed");
                continue;
            }
            size_t want = std::min(PsramJobPool::CHUNK_SIZE, st->_fileSize - st->_readOffset);
            bool   ok   = readSourceChunk(st, dst, want);
            if (st->_cancelled.load(std::memory_order_acquire)) {
                psramJobPool.noteFeederOutcome(FeederPhase::Cancelled);
                return FeederOutcome::Cancelled;
            }
            if (storageNeedsRecovery(*st)) {
                continue;  // discard any partial read; readOffset did not advance
            }
            if (!ok) {
                psramJobPool.noteFeederOutcome(FeederPhase::Faulted);
                return FeederOutcome::Faulted;
            }
            portENTER_CRITICAL(&st->_mux);
            st->_lens[slot] = static_cast<uint32_t>(want);
            st->_tail       = (slot + 1) % st->_chunkCount;
            ++st->_readyCount;
            st->_readOffset += want;
            if (st->_readOffset >= st->_fileSize) {
                st->_producerDone.store(true, std::memory_order_release);
            }
            portEXIT_CRITICAL(&st->_mux);
            psramJobPool.noteStreamedBytes(want);
            updateResumeReady(st);
        }
    }

    // True while closing/deleting a streaming source could release the SD
    // mount or run USB/VFS teardown during motion.  Hold/SafetyDoor are
    // included even after a hold completes so cleanup waits for resume/abort.
    bool sourceReleaseBlocked() {
        return inMotionState() || state_is(State::Hold) || state_is(State::SafetyDoor) || plan_get_current_block() != nullptr ||
               sys.step_control.executeHold || sys.step_control.executeSysMotion;
    }

    void feederTask(void* pv) {
        std::shared_ptr<PsramStreamState> state;
        {
            std::unique_ptr<FeederArg> arg(static_cast<FeederArg*>(pv));
            state = arg->state;
        }
        runFeeder(state);

        // Detach the source from the stream state before releasing it, so the
        // chunks/buffer can be freed when the channel drops its reference at
        // job teardown without waiting for motion to drain.
        InputFile*                          source = nullptr;
        std::shared_ptr<PsramStreamControl> control;
        PsramStreamState*                   rawState = state.get();
        if (state) {
            source         = state->_source;
            state->_source = nullptr;
            control        = state->_control;
        }
        state.reset();
        psramJobPool.noteFeederPhase(FeederPhase::Draining);

        if (source) {
            if (control) {
                while (!control->consumerReleased.load(std::memory_order_acquire) || sourceReleaseBlocked()) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
            delete source;
        }
        if (control) {
            control->resumeReady.store(false, std::memory_order_release);
            control->storageState.store(StoragePauseState::None, std::memory_order_release);
            psramJobPool.noteStorageState(StoragePauseState::None);
        }
        clearActiveStream(rawState);
        control.reset();
        psramJobPool.noteFeederExit();
        vTaskDelete(nullptr);
    }
}

bool psramJobStoragePaused() {
    auto state = activeStream();
    return state && state->_control && state->_control->storageState.load(std::memory_order_acquire) != StoragePauseState::None;
}

bool psramJobResumeReady() {
    auto state = activeStream();
    return state && state->_control && state->_control->storageState.load(std::memory_order_acquire) == StoragePauseState::Ready &&
           state->_control->resumeReady.load(std::memory_order_acquire);
}

void psramJobResumeFromStoragePause() {
    auto state = activeStream();
    if (!state || !state->_control) {
        return;
    }
    auto control = state->_control;
    if (control->storageState.load(std::memory_order_acquire) != StoragePauseState::Ready ||
        !control->resumeReady.load(std::memory_order_acquire)) {
        return;
    }
    control->resumeReady.store(false, std::memory_order_release);
    control->storageState.store(StoragePauseState::None, std::memory_order_release);
    psramJobPool.noteStorageResume();
    log_info("Resuming job after USB storage verification");
}

void psramJobPollStorage() {
    auto state = activeStream();
    if (!state || !state->_control || !state->_sourceIsSD) {
        return;
    }
    auto current = state->_control->storageState.load(std::memory_order_acquire);
    if ((current == StoragePauseState::None || current == StoragePauseState::Ready) && !state->producerDone() && !streamHostPresent()) {
        requestStoragePause(state, "USB storage removed");
    }
}


static Error computeBaselineHash(InputFile* source, size_t declared, uint8_t out[32]) {
    SHA256_CTX ctx;
    sha256_init(&ctx);
    uint8_t buf[2048];
    size_t  total = 0;
    for (;;) {
        int n = source->read(reinterpret_cast<char*>(buf), sizeof(buf));
        if (n < 0 || source->read_failed()) {
            return Error::FsFailedRead;
        }
        if (n == 0) {
            break;
        }
        sha256_update(&ctx, buf, n);
        total += static_cast<size_t>(n);
        feed_watchdog();
    }
    if (total != declared) {
        return Error::FsFailedRead;
    }
    sha256_final(&ctx, out);
    return Error::Ok;
}

Error waitForPsramFeederReady(Channel& out) {
    if (!psramJobPool.feederActive()) {
        return Error::Ok;
    }
    const TickType_t start   = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(500);
    while (psramJobPool.feederActive()) {
        if ((xTaskGetTickCount() - start) >= timeout) {
            auto stats = psramJobPool.stats();
            log_error_to(out,
                         "PSRAM stream still draining (state=" << psramFeederPhaseName(stats.feeder_phase) << ", free=" << stats.free_bytes
                                                                << ", active=" << stats.active_bytes << ")");
            psramJobPool.noteBusyReject();
            return Error::FsStreamDraining;
        }
        feed_watchdog();
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    return Error::Ok;
}

Error stagePsramJob(InputFile*& source, Channel& out, Channel*& result) {
    result = nullptr;
    if (!source) {
        return Error::FsFailedOpenFile;
    }
    Error waitErr = waitForPsramFeederReady(out);
    if (waitErr != Error::Ok) {
        return waitErr;
    }

    const std::string path     = source->path();
    size_t            declared = source->size();
    size_t            maxChunks = psramJobPool.stagingMaxChunks();
    size_t            available = maxChunks * PsramJobPool::CHUNK_SIZE;

    if (declared <= available) {
        PsramJobBuffer buffer;
        size_t         expectedChunks = (declared + PsramJobPool::CHUNK_SIZE - 1) / PsramJobPool::CHUNK_SIZE;
        if (expectedChunks && !buffer.reserveChunks(expectedChunks)) {
            log_error_to(out, "Out of memory reserving PSRAM job chunk index");
            psramJobPool.noteStageFailure();
            return Error::FsFileTooLarge;
        }

        size_t total = 0;
        while (total < declared) {
            if (total % PsramJobPool::CHUNK_SIZE == 0) {
                if (!buffer.acquireChunk()) {
                    log_error_to(out, "PSRAM job pool exhausted at " << total << " bytes");
                    psramJobPool.noteStageFailure();
                    return Error::FsFileTooLarge;
                }
            }
            size_t offset = total % PsramJobPool::CHUNK_SIZE;
            size_t want   = std::min<size_t>(PsramJobPool::CHUNK_SIZE - offset, 16 * 1024);
            want          = std::min(want, declared - total);
            int got       = source->read(reinterpret_cast<char*>(buffer.lastChunk() + offset), want);
            if (got <= 0 || source->read_failed()) {
                log_error_to(out, "File read failed during PSRAM staging after " << total << " of " << declared << " bytes");
                psramJobPool.noteStageFailure();
                return Error::FsFailedRead;
            }
            total += static_cast<size_t>(got);
            feed_watchdog();
        }

        buffer.setSize(total);
        try {
            result = new PsramInputFile(std::move(buffer), path);
        } catch (...) {
            log_error_to(out, "Out of memory creating PSRAM job channel");
            psramJobPool.noteStageFailure();
            return Error::FsFailedRead;
        }
        psramJobPool.noteStageSuccess(total);
        return Error::Ok;
    }

    // File is larger than the pool: prefill every available chunk, then hand
    // the remaining file to the low-priority feeder task.
    if (maxChunks == 0) {
        log_error_to(out, "PSRAM job pool is empty; cannot stream " << declared << " bytes");
        psramJobPool.noteStageFailure();
        return Error::FsFileTooLarge;
    }

    bool    sourceIsSD  = source->fpath().isSD();
    uint8_t fileHash[32] = {};
    bool    hasFileHash = false;
    if (sourceIsSD) {
        Error hashErr = computeBaselineHash(source, declared, fileHash);
        if (hashErr != Error::Ok) {
            log_error_to(out, "File read failed computing G-code SHA-256 before streaming");
            psramJobPool.noteStageFailure();
            return hashErr;
        }
        source->set_position(0);
        if (source->position() != 0 || source->read_failed()) {
            log_error_to(out, "File rewind failed after computing G-code SHA-256");
            psramJobPool.noteStageFailure();
            return Error::FsFailedRead;
        }
        hasFileHash = true;
    }

    PsramJobBuffer buffer;
    if (!buffer.reserveChunks(maxChunks)) {
        log_error_to(out, "Out of memory reserving PSRAM stream chunk index");
        psramJobPool.noteStageFailure();
        return Error::FsFileTooLarge;
    }
    for (size_t i = 0; i < maxChunks; ++i) {
        if (!buffer.acquireChunk()) {
            break;
        }
    }
    const size_t chunks    = buffer.chunkCount();
    const size_t prefilled = chunks * PsramJobPool::CHUNK_SIZE;
    if (chunks == 0 || declared <= prefilled) {
        log_error_to(out, "PSRAM job pool changed during streaming setup");
        psramJobPool.noteStageFailure();
        return Error::FsFileTooLarge;
    }

    size_t total = 0;
    for (size_t i = 0; i < chunks; ++i) {
        uint8_t* dst = buffer.chunkForWrite(i);
        size_t   got = 0;
        while (got < PsramJobPool::CHUNK_SIZE) {
            int n = source->read(reinterpret_cast<char*>(dst + got), PsramJobPool::CHUNK_SIZE - got);
            if (n <= 0 || source->read_failed()) {
                log_error_to(out, "File read failed during PSRAM stream prefill after " << total << " of " << declared << " bytes");
                psramJobPool.noteStageFailure();
                return Error::FsFailedRead;
            }
            got += static_cast<size_t>(n);
            feed_watchdog();
        }
        total += got;
    }

    std::shared_ptr<PsramStreamState> state;
    try {
        state             = std::make_shared<PsramStreamState>();
        state->_buffer    = std::move(buffer);
        state->_fileSize   = declared;
        state->_prefilled  = prefilled;
        state->_chunkCount = chunks;
        state->_head       = 0;
        state->_tail       = 0;
        state->_readyCount = chunks;
        state->_path       = path;
        state->_sourceIsSD = sourceIsSD;
        state->_readOffset = prefilled;
        state->_hasFileHash = hasFileHash;
        if (hasFileHash) {
            memcpy(state->_fileHash, fileHash, sizeof(fileHash));
        }
        state->_lens.assign(chunks, static_cast<uint32_t>(PsramJobPool::CHUNK_SIZE));
        state->_chunkFreedSem = xSemaphoreCreateBinary();
        state->_control       = std::make_shared<PsramStreamControl>();
    } catch (...) {
        log_error_to(out, "Out of memory creating PSRAM stream state");
        psramJobPool.noteStageFailure();
        return Error::FsFailedRead;
    }
    if (!state->valid()) {
        log_error_to(out, "PSRAM stream state initialization failed");
        psramJobPool.noteStageFailure();
        return Error::FsFailedRead;
    }

    // Ownership of the open source stream transfers to the feeder task.
    state->_source = source;
    source         = nullptr;
    psramJobPool.noteStreamStart();

    FeederArg* arg = nullptr;
    try {
        arg = new FeederArg { state };
    } catch (...) {
        log_error_to(out, "Out of memory creating PSRAM feeder argument");
        state->cancel();
        psramJobPool.noteStageFailure();
        return Error::FsFailedRead;
    }
    registerActiveStream(state);
    psramJobPool.noteFeederStart();
    if (xTaskCreateAffinitySet(feederTask, "psram_feed", 8192, arg, 1, (1 << 1), nullptr) != pdPASS) {
        delete arg;
        clearActiveStream(state.get());
        log_error_to(out, "Failed to create PSRAM feeder task");
        state->cancel();
        psramJobPool.noteFeederExit();
        psramJobPool.noteStageFailure();
        return Error::FsFailedRead;
    }

    try {
        result = new PsramStreamInputFile(state, path);
    } catch (...) {
        log_error_to(out, "Out of memory creating PSRAM streaming job channel");
        state->cancel();
        state->releaseConsumer();  // no channel exists to release it later
        psramJobPool.noteStageFailure();
        return Error::FsFailedRead;
    }
    return Error::Ok;
}

PsramInputFile::PsramInputFile(PsramJobBuffer&& buffer, const std::string& path) :
    Channel(path.c_str()), _buffer(std::move(buffer)), _path(path) {}

PsramInputFile::~PsramInputFile() {}

int PsramInputFile::nextByte() {
    if (_pos >= _buffer.size()) {
        return -1;
    }
    if (!_chunkPtr) {
        _chunkIndex  = _pos / PsramJobPool::CHUNK_SIZE;
        _chunkOffset = _pos % PsramJobPool::CHUNK_SIZE;
        _chunkPtr    = _buffer.chunk(_chunkIndex);
        if (!_chunkPtr) {
            return -1;
        }
    }
    uint8_t c = _chunkPtr[_chunkOffset++];
    ++_pos;
    if (_chunkOffset >= PsramJobPool::CHUNK_SIZE) {
        _chunkPtr = nullptr;
    }
    return c;
}

void PsramInputFile::set_position(size_t pos) {
    _pos      = std::min(pos, _buffer.size());
    _chunkPtr = nullptr;
}

Error PsramInputFile::readLine(char* line, size_t maxlen) {
    if (!line || maxlen == 0) {
        return Error::LineLengthExceeded;
    }

    size_t len      = 0;
    bool   too_long = false;
    int    c;
    while ((c = nextByte()) >= 0) {
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            ++_line_number;
            if (len == 0 && !too_long) {
                ++_blank_lines;
            }
            break;
        }
        if (len < maxlen - 1) {
            line[len++] = c;
        } else {
            too_long = true;
        }
    }
    line[len] = '\0';
    if (c < 0 && (len || too_long)) {
        ++_line_number;
    }
    if (too_long) {
        return Error::LineLengthExceeded;
    }
    return len || c >= 0 ? Error::Ok : Error::Eof;
}

void PsramInputFile::ack(Error status) {
    if (status != Error::Ok) {
        log_error(static_cast<int>(status) << " (" << errorString(status) << ") in " << name() << " at line " << lineNumber());
        if (status != Error::GcodeUnsupportedCommand) {
            notifyf("File job error", "Error:%d in %s at line: %d", status, name(), lineNumber());
            _pending_error = status;
        }
    }
}

void PsramInputFile::end_message() {
    _progress = "SD: ";
    _progress += name();
    _progress += ": Sent";
}

Error PsramInputFile::pollLine(char* line) {
    if (!line) {
        return Error::NoData;
    }
    if (_pending_error != Error::Ok) {
        return _pending_error;
    }
    if (_percent) {
        _percent = false;
        if (_line_number != (_blank_lines + 1)) {
            _ended = true;
        }
    }
    if (_ended) {
        end_message();
        return Error::Eof;
    }
    switch (auto err = readLine(line, Channel::maxLine)) {
        case Error::Ok: {
            float percent_complete = ((float)position()) * 100.0f / size();
            _progress              = "SD:" + formatFloat(percent_complete, 2) + "," + path();
        }
            return Error::Ok;
        case Error::Eof:
            end_message();
            return Error::Eof;
        default:
            _progress = "";
            return err;
    }
}

PsramStreamInputFile::PsramStreamInputFile(std::shared_ptr<PsramStreamState> stream, const std::string& path) :
    Channel(path.c_str()), _stream(std::move(stream)), _path(path) {}

PsramStreamInputFile::~PsramStreamInputFile() {
    if (_stream) {
        _stream->cancel();
        _stream->releaseConsumer();
    }
}

size_t PsramStreamInputFile::size() const {
    return _stream ? _stream->fileSize() : 0;
}

void PsramStreamInputFile::clearPartial() {
    _partialLen     = 0;
    _partialTooLong = false;
}

int PsramStreamInputFile::nextByte() {
    if (_failed) {
        return -1;
    }
    if (_stream->hasError()) {
        _failed       = true;
        _noByteStatus = 3;
        return -1;
    }
    while (!_chunkPtr) {
        const uint8_t* ptr = nullptr;
        uint32_t       len = 0;
        auto           status = _stream->acquireChunk(ptr, len);
        switch (status) {
            case StreamChunkStatus::Ok:
                if (len == 0) {
                    _stream->releaseChunk();
                    continue;
                }
                _chunkPtr    = ptr;
                _chunkLen    = len;
                _chunkOffset = 0;
                break;
            case StreamChunkStatus::NoData:
                _noByteStatus = 1;
                return -1;
            case StreamChunkStatus::Done:
                _noByteStatus = 2;
                return -1;
            default:
                _noByteStatus = 3;
                _failed       = true;
                return -1;
        }
    }
    uint8_t c = _chunkPtr[_chunkOffset++];
    ++_pos;
    _starved = false;
    if (_chunkOffset >= _chunkLen) {
        _stream->releaseChunk();
        _chunkPtr    = nullptr;
        _chunkLen    = 0;
        _chunkOffset = 0;
    }
    return c;
}

Error PsramStreamInputFile::readLine(char* line, size_t maxlen) {
    if (!line || maxlen == 0) {
        return Error::LineLengthExceeded;
    }
    if (_failed) {
        return Error::FsFailedRead;
    }
    const size_t cap = std::min(maxlen - 1, sizeof(_partial));
    for (;;) {
        if (_stream->storagePaused()) {
            _starved = false;
            return Error::NoData;
        }
        if (_failed || _stream->hasError()) {
            _failed = true;
            return Error::FsFailedRead;
        }
        int c = nextByte();
        if (c >= 0) {
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                ++_line_number;
                if (_partialLen == 0 && !_partialTooLong) {
                    ++_blank_lines;
                }
                size_t copyLen = std::min(_partialLen, maxlen - 1);
                memcpy(line, _partial, copyLen);
                line[copyLen] = '\0';
                bool tooLong  = _partialTooLong;
                clearPartial();
                return tooLong ? Error::LineLengthExceeded : Error::Ok;
            }
            if (!_partialTooLong) {
                if (_partialLen < cap) {
                    _partial[_partialLen++] = static_cast<char>(c);
                } else {
                    _partialTooLong = true;
                }
            }
            continue;
        }

        if (_stream->hasError() || _noByteStatus == 3) {
            _failed = true;
            return Error::FsFailedRead;
        }
        if (_noByteStatus == 2) {
            if (_partialLen || _partialTooLong) {
                ++_line_number;
                size_t copyLen = std::min(_partialLen, maxlen - 1);
                memcpy(line, _partial, copyLen);
                line[copyLen] = '\0';
                bool tooLong  = _partialTooLong;
                clearPartial();
                return tooLong ? Error::LineLengthExceeded : Error::Ok;
            }
            return Error::Eof;
        }

        if (!_starved) {
            _starved      = true;
            _starvedSince = millis();
        } else if (static_cast<uint32_t>(millis() - _starvedSince) >= 1000) {
            psramJobPool.noteUnderrun();
            log_error("PSRAM job stream underrun in " << _path);
            _failed = true;
            return Error::FsStreamUnderrun;
        }
        return Error::NoData;
    }
}

void PsramStreamInputFile::ack(Error status) {
    if (status != Error::Ok) {
        log_error(static_cast<int>(status) << " (" << errorString(status) << ") in " << name() << " at line " << lineNumber());
        if (status != Error::GcodeUnsupportedCommand) {
            notifyf("File job error", "Error:%d in %s at line: %d", status, name(), lineNumber());
            _pending_error = status;
        }
    }
}

void PsramStreamInputFile::end_message() {
    _progress = "SD: ";
    _progress += name();
    _progress += ": Sent";
}

Error PsramStreamInputFile::pollLine(char* line) {
    if (!line) {
        return Error::NoData;
    }
    if (_pending_error != Error::Ok) {
        return _pending_error;
    }
    if (_percent) {
        _percent = false;
        if (_line_number != (_blank_lines + 1)) {
            _ended = true;
        }
    }
    if (_ended) {
        end_message();
        return Error::Eof;
    }
    switch (auto err = readLine(line, Channel::maxLine)) {
        case Error::Ok: {
            float percent_complete = size() ? ((float)position()) * 100.0f / size() : 0.0f;
            _progress              = "SD:" + formatFloat(percent_complete, 2) + "," + path();
        }
            return Error::Ok;
        case Error::Eof:
            end_message();
            return Error::Eof;
        case Error::NoData:
            return Error::NoData;
        default:
            _progress = "";
            return err;
    }
}

void PsramStreamInputFile::set_position(size_t pos) {
    if (pos == _pos) {
        return;
    }
    log_error("Streaming PSRAM job cannot seek from " << _pos << " to " << pos << " in " << _path);
    _pending_error = Error::FsSeekUnsupported;
    _failed        = true;
}
