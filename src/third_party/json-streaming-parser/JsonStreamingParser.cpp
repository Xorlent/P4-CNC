/*
 * The MIT License (MIT)
 *
 * Copyright (c) 2015 by Daniel Eichhorn
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * Modified for P4-CNC (2026): hardened streaming JSON parser; see README.md.
 */

#include "JsonStreamingParser.h"

JsonStreamingParser::JsonStreamingParser(size_t maxDepth, size_t maxTokenLength) :
    _maxDepth(maxDepth == 0 ? 1 : (maxDepth > MAX_SUPPORTED_DEPTH ? MAX_SUPPORTED_DEPTH : maxDepth)),
    _maxTokenLength(maxTokenLength == 0 ? 1 : maxTokenLength) {
    reset();
}

void JsonStreamingParser::setListener(JsonListener* listener) {
    _listener = listener;
}

void JsonStreamingParser::reset() {
    _state          = State::Start;
    _error          = Error::None;
    _depth          = 0;
    _buffer.clear();
    _stringIsKey    = false;
    _unicodeValue   = 0;
    _unicodeDigits  = 0;
    _highSurrogate  = 0;
    _numberState    = 0;
    _literalTarget  = nullptr;
    _literalPos     = 0;
    _literalLength  = 0;
}

bool JsonStreamingParser::isWhitespace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool JsonStreamingParser::isDigit(char c) {
    return c >= '0' && c <= '9';
}

bool JsonStreamingParser::isHexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int JsonStreamingParser::hexValue(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

bool JsonStreamingParser::fail(Error error) {
    if (_error == Error::None) {
        _error = error;
        _state = State::Error;
    }
    return false;
}

bool JsonStreamingParser::appendChar(char c) {
    if (_buffer.size() >= _maxTokenLength) {
        return fail(Error::TokenTooLong);
    }
    _buffer.push_back(c);
    return true;
}

bool JsonStreamingParser::appendCodepoint(uint32_t codepoint) {
    if (codepoint <= 0x7F) {
        return appendChar(static_cast<char>(codepoint));
    }
    if (codepoint <= 0x7FF) {
        return appendChar(static_cast<char>(0xC0 | (codepoint >> 6))) && appendChar(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
    if (codepoint <= 0xFFFF) {
        if (codepoint >= 0xD800 && codepoint <= 0xDFFF) {
            return fail(Error::InvalidUnicode);
        }
        return appendChar(static_cast<char>(0xE0 | (codepoint >> 12))) && appendChar(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F))) &&
               appendChar(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
    if (codepoint <= 0x10FFFF) {
        return appendChar(static_cast<char>(0xF0 | (codepoint >> 18))) && appendChar(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F))) &&
               appendChar(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F))) && appendChar(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
    return fail(Error::InvalidUnicode);
}

bool JsonStreamingParser::parse(char c) {
    if (_error != Error::None) {
        return false;
    }
    if (_listener == nullptr) {
        return fail(Error::NullListener);
    }
    return processChar(c);
}

bool JsonStreamingParser::parse(std::string_view input) {
    for (char c : input) {
        if (!parse(c)) {
            return false;
        }
    }
    return true;
}

bool JsonStreamingParser::finish() {
    if (_error != Error::None) {
        return false;
    }
    if (_state == State::Done) {
        return true;
    }
    if (_state == State::Start) {
        return fail(Error::EmptyDocument);
    }
    if (_state == State::Number && _depth == 0) {
        if (!finishNumber()) {
            return false;
        }
        return _state == State::Done;
    }
    return fail(Error::UnexpectedEnd);
}

bool JsonStreamingParser::processChar(char c) {
    switch (_state) {
        case State::Error:
            return false;
        case State::Done:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            return fail(Error::TrailingCharacters);
        case State::Start:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            _listener->startDocument();
            return beginValue(c);
        case State::Value:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            return beginValue(c);
        case State::ArrayFirst:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            if (c == ']') {
                return closeContainer(Container::Array);
            }
            return beginValue(c);
        case State::ArrayNext:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            return beginValue(c);
        case State::ObjectFirst:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            if (c == '}') {
                return closeContainer(Container::Object);
            }
            if (c == '"') {
                return beginString(true);
            }
            return fail(Error::UnexpectedCharacter);
        case State::ObjectNext:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            if (c == '"') {
                return beginString(true);
            }
            return fail(Error::UnexpectedCharacter);
        case State::Colon:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            if (c != ':') {
                return fail(Error::UnexpectedCharacter);
            }
            _state = State::Value;
            return true;
        case State::AfterValue:
            if (isWhitespace(c)) {
                _listener->whitespace(c);
                return true;
            }
            return processAfterValue(c);
        case State::String:
            return processString(c);
        case State::Escape:
            return processEscape(c);
        case State::Unicode:
            return processUnicode(c);
        case State::Number:
            return processNumber(c);
        case State::Literal:
            return processLiteral(c);
    }
    return fail(Error::InvalidToken);
}

bool JsonStreamingParser::beginValue(char c) {
    if (c == '{') {
        return beginObject();
    }
    if (c == '[') {
        return beginArray();
    }
    if (c == '"') {
        return beginString(false);
    }
    if (c == '-' || isDigit(c)) {
        return beginNumber(c);
    }
    if (c == 't' || c == 'f' || c == 'n') {
        return beginLiteral(c);
    }
    return fail(Error::UnexpectedCharacter);
}

bool JsonStreamingParser::beginObject() {
    if (_depth >= _maxDepth || _depth >= MAX_SUPPORTED_DEPTH) {
        return fail(Error::MaxDepthExceeded);
    }
    _listener->startObject();
    _stack[_depth++] = Container::Object;
    _state           = State::ObjectFirst;
    return true;
}

bool JsonStreamingParser::beginArray() {
    if (_depth >= _maxDepth || _depth >= MAX_SUPPORTED_DEPTH) {
        return fail(Error::MaxDepthExceeded);
    }
    _listener->startArray();
    _stack[_depth++] = Container::Array;
    _state           = State::ArrayFirst;
    return true;
}

bool JsonStreamingParser::beginString(bool isKey) {
    _buffer.clear();
    _stringIsKey   = isKey;
    _highSurrogate = 0;
    _state         = State::String;
    return true;
}

bool JsonStreamingParser::beginNumber(char c) {
    _buffer.clear();
    if (c == '-') {
        _numberState = 0;
    } else if (c == '0') {
        _numberState = 1;
    } else {
        _numberState = 2;
    }
    _state = State::Number;
    return appendChar(c);
}

bool JsonStreamingParser::beginLiteral(char c) {
    if (c == 't') {
        _literalTarget = "true";
        _literalLength = 4;
    } else if (c == 'f') {
        _literalTarget = "false";
        _literalLength = 5;
    } else if (c == 'n') {
        _literalTarget = "null";
        _literalLength = 4;
    } else {
        return fail(Error::UnexpectedCharacter);
    }
    _literalPos = 1;
    _state      = State::Literal;
    return true;
}

bool JsonStreamingParser::processString(char c) {
    if (_highSurrogate != 0) {
        if (c == '\\') {
            _state = State::Escape;
            return true;
        }
        return fail(Error::InvalidUnicode);
    }
    if (c == '"') {
        return finishString();
    }
    if (c == '\\') {
        _state = State::Escape;
        return true;
    }
    if (static_cast<unsigned char>(c) < 0x20) {
        return fail(Error::ControlCharacter);
    }
    return appendChar(c);
}

bool JsonStreamingParser::finishString() {
    if (_highSurrogate != 0) {
        return fail(Error::InvalidUnicode);
    }
    if (_stringIsKey) {
        _listener->key(std::string_view(_buffer));
        _buffer.clear();
        _state = State::Colon;
        return true;
    }
    _listener->value(std::string_view(_buffer));
    _buffer.clear();
    completeValue();
    return true;
}

bool JsonStreamingParser::processEscape(char c) {
    if (_highSurrogate != 0) {
        if (c != 'u') {
            return fail(Error::InvalidUnicode);
        }
        _unicodeValue  = 0;
        _unicodeDigits = 0;
        _state         = State::Unicode;
        return true;
    }
    switch (c) {
        case '"':
            _state = State::String;
            return appendChar('"');
        case '\\':
            _state = State::String;
            return appendChar('\\');
        case '/':
            _state = State::String;
            return appendChar('/');
        case 'b':
            _state = State::String;
            return appendChar('\b');
        case 'f':
            _state = State::String;
            return appendChar('\f');
        case 'n':
            _state = State::String;
            return appendChar('\n');
        case 'r':
            _state = State::String;
            return appendChar('\r');
        case 't':
            _state = State::String;
            return appendChar('\t');
        case 'u':
            _unicodeValue  = 0;
            _unicodeDigits = 0;
            _state         = State::Unicode;
            return true;
        default:
            return fail(Error::InvalidEscape);
    }
}

bool JsonStreamingParser::processUnicode(char c) {
    if (!isHexDigit(c)) {
        return fail(Error::InvalidUnicode);
    }
    _unicodeValue = (_unicodeValue << 4) | static_cast<uint32_t>(hexValue(c));
    ++_unicodeDigits;
    if (_unicodeDigits < 4) {
        return true;
    }

    uint32_t codepoint = _unicodeValue;
    _unicodeValue      = 0;
    _unicodeDigits     = 0;

    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
        if (_highSurrogate != 0) {
            return fail(Error::InvalidUnicode);
        }
        _highSurrogate = codepoint;
        _state         = State::String;
        return true;
    }
    if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
        if (_highSurrogate == 0) {
            return fail(Error::InvalidUnicode);
        }
        uint32_t combined = 0x10000u + ((_highSurrogate - 0xD800u) << 10) + (codepoint - 0xDC00u);
        _highSurrogate    = 0;
        _state            = State::String;
        return appendCodepoint(combined);
    }
    if (_highSurrogate != 0) {
        return fail(Error::InvalidUnicode);
    }
    _state = State::String;
    return appendCodepoint(codepoint);
}

bool JsonStreamingParser::processNumber(char c) {
    bool consumed = true;
    switch (_numberState) {
        case 0:
            if (c == '0') {
                _numberState = 1;
            } else if (c >= '1' && c <= '9') {
                _numberState = 2;
            } else {
                return fail(Error::InvalidNumber);
            }
            break;
        case 1:
            if (isDigit(c)) {
                return fail(Error::InvalidNumber);
            }
            if (c == '.') {
                _numberState = 3;
            } else if (c == 'e' || c == 'E') {
                _numberState = 5;
            } else {
                consumed = false;
            }
            break;
        case 2:
            if (isDigit(c)) {
                // stay in integer digits
            } else if (c == '.') {
                _numberState = 3;
            } else if (c == 'e' || c == 'E') {
                _numberState = 5;
            } else {
                consumed = false;
            }
            break;
        case 3:
            if (isDigit(c)) {
                _numberState = 4;
            } else {
                return fail(Error::InvalidNumber);
            }
            break;
        case 4:
            if (isDigit(c)) {
                // stay in fraction digits
            } else if (c == 'e' || c == 'E') {
                _numberState = 5;
            } else {
                consumed = false;
            }
            break;
        case 5:
            if (c == '+' || c == '-') {
                _numberState = 6;
            } else if (isDigit(c)) {
                _numberState = 7;
            } else {
                return fail(Error::InvalidNumber);
            }
            break;
        case 6:
            if (isDigit(c)) {
                _numberState = 7;
            } else {
                return fail(Error::InvalidNumber);
            }
            break;
        case 7:
            if (isDigit(c)) {
                // stay in exponent digits
            } else {
                consumed = false;
            }
            break;
        default:
            return fail(Error::InvalidNumber);
    }
    if (consumed) {
        return appendChar(c);
    }
    if (!finishNumber()) {
        return false;
    }
    return processChar(c);
}

bool JsonStreamingParser::finishNumber() {
    if (_numberState != 1 && _numberState != 2 && _numberState != 4 && _numberState != 7) {
        return fail(Error::InvalidNumber);
    }
    _listener->value(std::string_view(_buffer));
    _buffer.clear();
    completeValue();
    return true;
}

bool JsonStreamingParser::processLiteral(char c) {
    if (_literalTarget == nullptr || _literalPos >= _literalLength || c != _literalTarget[_literalPos]) {
        return fail(Error::InvalidLiteral);
    }
    ++_literalPos;
    if (_literalPos == _literalLength) {
        _listener->value(std::string_view(_literalTarget, _literalLength));
        completeValue();
    }
    return true;
}

bool JsonStreamingParser::processAfterValue(char c) {
    if (_depth == 0) {
        return fail(Error::UnexpectedCharacter);
    }
    Container top = _stack[_depth - 1];
    if (top == Container::Object) {
        if (c == '}') {
            return closeContainer(Container::Object);
        }
        if (c == ',') {
            _state = State::ObjectNext;
            return true;
        }
        return fail(Error::UnexpectedCharacter);
    }
    if (c == ']') {
        return closeContainer(Container::Array);
    }
    if (c == ',') {
        _state = State::ArrayNext;
        return true;
    }
    return fail(Error::UnexpectedCharacter);
}

bool JsonStreamingParser::closeContainer(Container expected) {
    if (_depth == 0 || _stack[_depth - 1] != expected) {
        return fail(Error::UnexpectedCharacter);
    }
    --_depth;
    if (expected == Container::Object) {
        _listener->endObject();
    } else {
        _listener->endArray();
    }
    completeValue();
    return true;
}

void JsonStreamingParser::completeValue() {
    if (_depth == 0) {
        _listener->endDocument();
        _state = State::Done;
    } else {
        _state = State::AfterValue;
    }
}

const char* JsonStreamingParser::errorName(Error error) {
    switch (error) {
        case Error::None:
            return "None";
        case Error::NullListener:
            return "NullListener";
        case Error::EmptyDocument:
            return "EmptyDocument";
        case Error::InvalidToken:
            return "InvalidToken";
        case Error::UnexpectedCharacter:
            return "UnexpectedCharacter";
        case Error::ControlCharacter:
            return "ControlCharacter";
        case Error::InvalidEscape:
            return "InvalidEscape";
        case Error::InvalidUnicode:
            return "InvalidUnicode";
        case Error::InvalidNumber:
            return "InvalidNumber";
        case Error::InvalidLiteral:
            return "InvalidLiteral";
        case Error::MaxDepthExceeded:
            return "MaxDepthExceeded";
        case Error::TokenTooLong:
            return "TokenTooLong";
        case Error::UnexpectedEnd:
            return "UnexpectedEnd";
        case Error::TrailingCharacters:
            return "TrailingCharacters";
    }
    return "Unknown";
}

const char* JsonStreamingParser::errorMessage() const {
    switch (_error) {
        case Error::None:
            return "no error";
        case Error::NullListener:
            return "listener not set";
        case Error::EmptyDocument:
            return "empty JSON document";
        case Error::InvalidToken:
            return "invalid JSON token";
        case Error::UnexpectedCharacter:
            return "unexpected character";
        case Error::ControlCharacter:
            return "unescaped control character in string";
        case Error::InvalidEscape:
            return "invalid escape sequence";
        case Error::InvalidUnicode:
            return "invalid Unicode escape sequence";
        case Error::InvalidNumber:
            return "invalid number";
        case Error::InvalidLiteral:
            return "invalid literal";
        case Error::MaxDepthExceeded:
            return "maximum nesting depth exceeded";
        case Error::TokenTooLong:
            return "token exceeds maximum length";
        case Error::UnexpectedEnd:
            return "unexpected end of document";
        case Error::TrailingCharacters:
            return "trailing characters after document";
    }
    return "unknown error";
}
