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

#pragma once

#include "JsonListener.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

class JsonStreamingParser {
public:
    enum class Error : uint8_t {
        None = 0,
        NullListener,
        EmptyDocument,
        InvalidToken,
        UnexpectedCharacter,
        ControlCharacter,
        InvalidEscape,
        InvalidUnicode,
        InvalidNumber,
        InvalidLiteral,
        MaxDepthExceeded,
        TokenTooLong,
        UnexpectedEnd,
        TrailingCharacters,
    };

    static constexpr size_t   DEFAULT_MAX_DEPTH        = 32;
    static constexpr size_t   MAX_SUPPORTED_DEPTH      = 64;
    static constexpr size_t   DEFAULT_MAX_TOKEN_LENGTH = 4096;

    explicit JsonStreamingParser(size_t maxDepth = DEFAULT_MAX_DEPTH, size_t maxTokenLength = DEFAULT_MAX_TOKEN_LENGTH);

    void setListener(JsonListener* listener);

    bool parse(char c);
    bool parse(std::string_view input);
    bool finish();
    void reset();

    bool        ok() const { return _error == Error::None; }
    bool        done() const { return _state == State::Done; }
    Error       error() const { return _error; }
    const char* errorMessage() const;
    static const char* errorName(Error error);

private:
    enum class State : uint8_t {
        Start,
        Value,
        ArrayFirst,
        ArrayNext,
        ObjectFirst,
        ObjectNext,
        Colon,
        AfterValue,
        String,
        Escape,
        Unicode,
        Number,
        Literal,
        Done,
        Error,
    };

    enum class Container : uint8_t { Object, Array };

    size_t          _maxDepth;
    size_t          _maxTokenLength;
    State           _state = State::Start;
    Error           _error = Error::None;
    JsonListener*   _listener = nullptr;
    std::array<Container, MAX_SUPPORTED_DEPTH> _stack{};
    size_t          _depth = 0;

    std::string     _buffer;
    bool            _stringIsKey = false;

    uint32_t        _unicodeValue = 0;
    uint8_t         _unicodeDigits = 0;
    uint32_t        _highSurrogate = 0;

    uint8_t         _numberState = 0;

    const char*     _literalTarget = nullptr;
    uint8_t         _literalPos = 0;
    uint8_t         _literalLength = 0;

    bool fail(Error error);
    bool processChar(char c);
    bool beginValue(char c);
    bool beginObject();
    bool beginArray();
    bool beginString(bool isKey);
    bool beginNumber(char c);
    bool beginLiteral(char c);
    bool processString(char c);
    bool processEscape(char c);
    bool processUnicode(char c);
    bool processNumber(char c);
    bool processLiteral(char c);
    bool processAfterValue(char c);
    bool finishNumber();
    bool finishString();
    bool closeContainer(Container expected);
    void completeValue();
    bool appendChar(char c);
    bool appendCodepoint(uint32_t codepoint);

    static bool isWhitespace(char c);
    static bool isDigit(char c);
    static bool isHexDigit(char c);
    static int  hexValue(char c);
};
