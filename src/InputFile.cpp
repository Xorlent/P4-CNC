// Copyright (c) 2021 -	Mitch Bradley
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "InputFile.h"

#include "Report.h"

InputFile::InputFile(const Volume& defaultFs, const char* path) : FileStream(path, "r", defaultFs) {}
/*
  Read a line from the file
  Returns Error::Ok if a line was read, even if the line was empty.
  Returns Error::EOF on end of file.
  Returns other Error code on error, after displaying a message.
*/
Error InputFile::readLine(char* line, size_t maxlen) {
    // maxlen is the total capacity of `line`, including the terminating NUL.
    // Reject an over-capacity line as a whole rather than returning a prefix
    // that could be executed as a shorter, different command.
    if (!line || maxlen == 0) {
        return Error::LineLengthExceeded;
    }

    size_t len      = 0;
    bool   too_long = false;
    int    c;
    while ((c = read()) >= 0) {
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
            // Keep consuming through the delimiter so the next line starts at
            // the correct file position, but never hand back this prefix.
            too_long = true;
        }
    }
    line[len] = '\0';
    if (read_failed()) {
        // An I/O error is not end of file.  Do not hand back the partial line
        // either: a truncated GCode line is a wrong move, not a short one.
        return Error::FsFailedRead;
    }
    if (c < 0 && (len || too_long)) {
        // Hit EOF without a trailing newline.  Count the final line even if it
        // was rejected for length.
        ++_line_number;
    }
    if (too_long) {
        return Error::LineLengthExceeded;
    }
    return len || c >= 0 ? Error::Ok : Error::Eof;
}

void InputFile::ack(Error status) {
    if (status != Error::Ok) {
        log_error(static_cast<int>(status) << " (" << errorString(status) << ") in " << name() << " at line " << lineNumber());
        if (status != Error::GcodeUnsupportedCommand) {
            // Do not stop on unsupported commands because most senders do not stop.
            // Stop the file job on other errors
            notifyf("File job error", "Error:%d in %s at line: %d", status, name().c_str(), lineNumber());
            _pending_error = status;
        }
    }
}

void InputFile::end_message() {
    _progress = "SD: ";
    _progress += name();
    _progress += ": Sent";
}

Error InputFile::pollLine(char* line) {
    // File input never returns realtime characters, so we do nothing
    // if line is null.
    if (!line) {
        return Error::NoData;
    }
    if (_pending_error != Error::Ok) {
        return _pending_error;
    }
    if (_percent) {
        _percent = false;
        // If the first non-blank line in the file is a % line, it denotes start-of-file.
        // Otherwise a % line causes the rest of the file to be skipped, per
        // https://linuxcnc.org/docs/html/gcode/overview.html#gcode:file-requirements
        // The line with % is not blank, so if it is the first non-blank line
        // _line_number will be one more than _blank_lines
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

            _progress = "SD:" + formatFloat(percent_complete, 2) + "," + path();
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

InputFile::~InputFile() {}
