// Copyright (c) 2025 - FluidNC Contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// HTTP Command for P4-CNC
// Allows GCode programs to make outgoing HTTP requests to external services.
//
// Usage: $HTTP/COMMAND=url or $HTTP/COMMAND=url{json_options} or $HTTP/COMMAND=@commandname
//
// JSON options:
//   method  - HTTP method (GET, POST, PUT, DELETE). Default: GET (POST if body present)
//   timeout - Request timeout in ms (max 10000). Default: 5000
//   body    - Request body string
//   headers - Object of custom headers, e.g. {"Authorization":"Bearer xyz"}
//   extract       - Object mapping GCode params to JSON keys, e.g. {"_temp":"temperature"}
//   halt_on_error - If true (default), errors halt GCode. If false, errors set _HTTP_STATUS=0
//
// Token substitution:
//   Long tokens (like JWT auth tokens) can be stored in /localfs/http_settings.json and
//   referenced using ${token_name} syntax. This avoids the 255-char GCode line limit.
//
// Command substitution:
//   Long URLs or complete HTTP requests can be stored in /localfs/http_settings.json and
//   referenced using @commandname syntax. This is useful for complex requests that exceed
//   the 255-char GCode line limit. The command value replaces the entire @commandname.
//
//   Settings file format (JSON):
//     {
//       "tokens": { "ha_token": "Bearer eyJhbGciOiJIUzI1NiIs..." },
//       "commands": {
//         "fetch_temp": "http://sensor:8000/api/temperature",
//         "nested_cmd": "http://api/complex{\"method\":\"POST\",\"body\":\"{...}\",\"headers\":{...}}"
//       }
//     }
//
//   Usage in GCode:
//     $HTTP/COMMAND=@fetch_temp
//     $HTTP/COMMAND=@nested_cmd
//
//   Settings are loaded at startup. Use $HTTP/Settings/Load to reload without reboot.
//
// Examples:
//   $HTTP/COMMAND=http://example.com/api
//   $HTTP/COMMAND=http://example.com/api{"method":"POST","body":"{\"key\":\"value\"}"}
//   $HTTP/COMMAND=http://metrics.local/log{"halt_on_error":false}
//   $HTTP/COMMAND=http://ha:8123/api{"headers":{"Authorization":"${ha_token}"}}
//   $HTTP/COMMAND=@fetch_temp
//
// GCode parameters set after request:
//   _HTTP_STATUS       - HTTP status code (0 if connection failed)
//   _HTTP_RESPONSE_LEN - Response body length
//   Plus any parameters defined in "extract" option
//
// Note: All GCode parameters are floats. Only numeric JSON values can be extracted.
// String values in JSON responses cannot be stored in parameters.
//
// Example with extraction:
//   ; Server returns: {"temperature": 25.5, "pressure": 101.3}
//   $HTTP/COMMAND=http://sensor/api{"extract":{"_temp":"temperature","_psi":"pressure"}}
//   ; Now use in GCode:
//   #<_safe> = [#<_temp> LT 50]  ; Check if temperature < 50
//   o100 if [#<_safe> EQ 0]
//     M0 (Temperature too high!)
//   o100 endif
//
// Limitations:
//   - Blocks GCode processing (not stepper motion) during request
//   - Maximum timeout: 10 seconds
//   - Only works when the network is connected
//   - HTTPS certificates are not validated

#include "HttpCommand.h"
#include "HttpCommandParser.h"

#include "System.h"
#include "Protocol.h"
#include "Parameters.h"
#include "Report.h"
#include "Module.h"
#include "FluidPath.h"
#include "FileStream.h"
#include "NetSettings.h"

#include <Arduino.h>
#include <NetworkClient.h>
#include <NetworkClientSecure.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string_view>
#include <vector>

namespace WebUI {

    namespace {
        bool isHttpTokenChar(unsigned char c) {
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
                return true;
            }
            switch (c) {
                case '!':
                case '#':
                case '$':
                case '%':
                case '&':
                case '\'':
                case '*':
                case '+':
                case '-':
                case '.':
                case '^':
                case '_':
                case '`':
                case '|':
                case '~':
                    return true;
                default:
                    return false;
            }
        }

        bool isValidMethod(std::string_view method) {
            if (method.empty() || method.size() > 32) {
                return false;
            }
            for (char c : method) {
                if (!isHttpTokenChar(static_cast<unsigned char>(c))) {
                    return false;
                }
            }
            return true;
        }

        bool isValidHeaderName(std::string_view name) {
            if (name.empty()) {
                return false;
            }
            for (char c : name) {
                if (!isHttpTokenChar(static_cast<unsigned char>(c))) {
                    return false;
                }
            }
            return true;
        }

        bool isValidHeaderValue(std::string_view value) {
            for (char c : value) {
                unsigned char uc = static_cast<unsigned char>(c);
                if (uc == 0 || uc == '\r' || uc == '\n' || uc == 0x7f || (uc < 0x20 && uc != '\t')) {
                    return false;
                }
            }
            return true;
        }

        bool hasControlOrSpace(std::string_view s) {
            for (char c : s) {
                unsigned char uc = static_cast<unsigned char>(c);
                if (uc <= 0x20 || uc == 0x7f) {
                    return true;
                }
            }
            return false;
        }

        bool parseUint32(std::string_view s, uint32_t& out) {
            if (s.empty()) {
                return false;
            }
            uint32_t value = 0;
            for (char c : s) {
                if (c < '0' || c > '9') {
                    return false;
                }
                uint32_t digit = static_cast<uint32_t>(c - '0');
                if (value > (0xFFFFFFFFu - digit) / 10u) {
                    return false;
                }
                value = value * 10u + digit;
            }
            out = value;
            return true;
        }

        bool parseFloatStrict(std::string_view s, float& out) {
            if (s.empty()) {
                return false;
            }
            std::string text(s);
            char*       end   = nullptr;
            float       value = std::strtof(text.c_str(), &end);
            if (end == text.c_str() || end != text.c_str() + text.size() || !std::isfinite(value)) {
                return false;
            }
            out = value;
            return true;
        }

        bool validateRequest(const HttpRequest& request) {
            if (!isValidMethod(request.method)) {
                return false;
            }
            if (request.url.empty() || hasControlOrSpace(request.url)) {
                return false;
            }
            for (const auto& header : request.headers) {
                if (!isValidHeaderName(header.first) || !isValidHeaderValue(header.second)) {
                    return false;
                }
            }
            return true;
        }
    }  // namespace

    // Static member initialization
    std::map<std::string, std::string> HttpCommand::_tokens;
    std::map<std::string, std::string> HttpCommand::_commands;
    std::mutex                         HttpCommand::_mutex;

    // ============================================================================
    // Token loading and substitution
    // ============================================================================

    void HttpCommand::load_tokens() {
        std::map<std::string, std::string> tokens;
        std::map<std::string, std::string> commands;

        try {
            FileStream file { SETTINGS_FILE_PATH, "r" };

            JsonStreamingParser parser;
            TokenFileListener   listener(tokens, commands);
            parser.setListener(&listener);

            char c;
            while (file.read(&c, 1) == 1) {
                if (!parser.parse(c)) {
                    log_error("HTTP: Invalid JSON in " << SETTINGS_FILE_PATH << ": " << parser.errorMessage());
                    std::lock_guard<std::mutex> lock(_mutex);
                    _tokens.clear();
                    _commands.clear();
                    return;
                }
            }
            if (file.read_failed()) {
                log_error("HTTP: Read failed for " << SETTINGS_FILE_PATH);
                std::lock_guard<std::mutex> lock(_mutex);
                _tokens.clear();
                _commands.clear();
                return;
            }
            if (!parser.finish()) {
                log_error("HTTP: Invalid JSON in " << SETTINGS_FILE_PATH << ": " << parser.errorMessage());
                std::lock_guard<std::mutex> lock(_mutex);
                _tokens.clear();
                _commands.clear();
                return;
            }

            size_t tokenCount   = tokens.size();
            size_t commandCount = commands.size();
            for (const auto& token : tokens) {
                log_debug("HTTP: Token '" << token.first << "' (" << token.second.length() << " chars)");
            }
            for (const auto& cmd : commands) {
                log_debug("HTTP: Command '" << cmd.first << "' = " << cmd.second);
            }
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _tokens   = std::move(tokens);
                _commands = std::move(commands);
            }
            log_info("HTTP: Loaded " << tokenCount << " tokens and " << commandCount << " commands from " << SETTINGS_FILE_PATH);
        } catch (const ErrorException& err) {
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _tokens.clear();
                _commands.clear();
            }
            log_debug("HTTP: No settings file at " << SETTINGS_FILE_PATH << " (" << errorString(err.error()) << ")");
        } catch (const std::exception& ex) {
            {
                std::lock_guard<std::mutex> lock(_mutex);
                _tokens.clear();
                _commands.clear();
            }
            log_warn("HTTP: Failed to load settings from " << SETTINGS_FILE_PATH << ": " << ex.what());
        }
    }

    std::string HttpCommand::substitute_tokens(const std::string& input) {
        std::string              result = input;
        size_t                   pos    = 0;
        std::vector<std::string> unknownTokens;

        {
            std::lock_guard<std::mutex> lock(_mutex);
            while ((pos = result.find("${", pos)) != std::string::npos) {
                size_t end = result.find("}", pos + 2);
                if (end == std::string::npos) {
                    break;
                }

                std::string token_name = result.substr(pos + 2, end - pos - 2);
                auto        it         = _tokens.find(token_name);

                if (it != _tokens.end()) {
                    result.replace(pos, end - pos + 1, it->second);
                    pos += it->second.length();
                } else {
                    unknownTokens.push_back(token_name);
                    pos = end + 1;
                }
            }
        }

        for (const auto& name : unknownTokens) {
            log_warn("HTTP: Unknown token '${" << name << "}'");
        }
        return result;
    }

    // ============================================================================
    // HttpOptionsListener implementation
    // Parses JSON like: {"method":"POST","timeout":5000,"headers":{...},"extract":{...}}
    // ============================================================================

    void HttpOptionsListener::startDocument() {
        _depth     = 0;
        _inHeaders = false;
        _inExtract = false;
        _valid     = true;
        _currentKey.clear();
        _nestedKey.clear();
    }

    void HttpOptionsListener::key(std::string_view key) {
        if (_depth == 1) {
            _currentKey.assign(key);
        } else if (_depth == 2 && (_inHeaders || _inExtract)) {
            _nestedKey.assign(key);
        }
    }

    void HttpOptionsListener::value(std::string_view value) {
        if (_depth == 1) {
            if (_currentKey == "method") {
                if (!isValidMethod(value)) {
                    _valid = false;
                } else {
                    _request.method.assign(value);
                }
            } else if (_currentKey == "timeout") {
                uint32_t timeout = 0;
                if (!parseUint32(value, timeout)) {
                    _valid = false;
                } else {
                    _request.timeout_ms = std::min(timeout, HttpCommand::MAX_TIMEOUT_MS);
                }
            } else if (_currentKey == "body") {
                _request.body.assign(value);
                if (_request.method == "GET") {
                    _request.method = "POST";
                }
            } else if (_currentKey == "halt_on_error") {
                if (value == "true" || value == "1") {
                    _request.fail_on_error = true;
                } else if (value == "false" || value == "0") {
                    _request.fail_on_error = false;
                } else {
                    _valid = false;
                }
            }
        } else if (_depth == 2) {
            if (_inHeaders) {
                if (!isValidHeaderName(_nestedKey) || !isValidHeaderValue(value)) {
                    _valid = false;
                } else {
                    _request.headers[_nestedKey] = std::string(value);
                }
            } else if (_inExtract) {
                if (_nestedKey.empty() || value.empty()) {
                    _valid = false;
                } else {
                    _request.extract[_nestedKey] = std::string(value);
                }
            }
        }
    }

    void HttpOptionsListener::startObject() {
        _depth++;
        if (_depth == 2) {
            _nestedKey.clear();
            if (_currentKey == "headers") {
                _inHeaders = true;
            } else if (_currentKey == "extract") {
                _inExtract = true;
            }
        }
    }

    void HttpOptionsListener::endObject() {
        if (_depth == 2) {
            _inHeaders = false;
            _inExtract = false;
            _nestedKey.clear();
        }
        if (_depth > 0) {
            _depth--;
        }
    }

    void HttpOptionsListener::startArray() {
        _depth++;
    }

    void HttpOptionsListener::endArray() {
        if (_depth > 0) {
            _depth--;
        }
    }

    void HttpOptionsListener::endDocument() {}

    // ============================================================================
    // ValueExtractorListener implementation
    // Extracts specific float values from JSON response body
    // ============================================================================

    void ValueExtractorListener::key(std::string_view key) {
        if (_depth == 1) {
            _currentKey.assign(key);
        }
    }

    void ValueExtractorListener::value(std::string_view value) {
        if (_depth == 1 && !_currentKey.empty()) {
            for (auto it = _extractMap.begin(); it != _extractMap.end(); ++it) {
                if (it->second == _currentKey && _found.find(it->first) == _found.end()) {
                    float floatVal = 0.0f;
                    if (!parseFloatStrict(value, floatVal)) {
                        log_warn("HTTP: Non-numeric value for key '" << _currentKey << "'");
                        return;
                    }
                    _found[it->first] = floatVal;
                    break;
                }
            }
        }
    }

    void ValueExtractorListener::startObject() {
        _depth++;
    }

    void ValueExtractorListener::endObject() {
        if (_depth > 0) {
            _depth--;
        }
    }

    void ValueExtractorListener::commit() {
        for (const auto& entry : _found) {
            auto mapIt = _extractMap.find(entry.first);
            if (mapIt == _extractMap.end()) {
                continue;
            }
            set_named_param(entry.first.c_str(), entry.second);
            log_debug("HTTP: Extracted " << entry.first << " = " << entry.second);
            _extractMap.erase(mapIt);
        }
        _found.clear();
    }

    // ============================================================================
    // TokenFileListener implementation
    // Parses JSON like: {"tokens":{"token_name":"token_value",...}}
    // ============================================================================

    void TokenFileListener::startDocument() {
        _depth      = 0;
        _inTokens   = false;
        _inCommands = false;
        _currentKey.clear();
    }

    void TokenFileListener::key(std::string_view key) {
        _currentKey.assign(key);
    }

    void TokenFileListener::value(std::string_view value) {
        if (_inTokens && _depth == 2 && !_currentKey.empty()) {
            _tokens[_currentKey] = std::string(value);
        } else if (_inCommands && _depth == 2 && !_currentKey.empty()) {
            _commands[_currentKey] = std::string(value);
        }
    }

    void TokenFileListener::startObject() {
        _depth++;
        if (_depth == 2) {
            if (_currentKey == "tokens") {
                _inTokens = true;
            } else if (_currentKey == "commands") {
                _inCommands = true;
            }
        }
    }

    void TokenFileListener::endObject() {
        if (_depth == 2) {
            _inTokens   = false;
            _inCommands = false;
        }
        if (_depth > 0) {
            _depth--;
        }
    }

    // ============================================================================
    // State check and command handler
    // ============================================================================

    bool http_state_check() {
        // Block during states where HTTP requests are inappropriate
        if (state_is(State::Homing)) {
            return true;  // Block
        }
        if (state_is(State::Jog)) {
            return true;  // Block
        }
        if (state_is(State::SafetyDoor)) {
            return true;  // Block
        }
        if (state_is(State::Sleep)) {
            return true;  // Block
        }
        return false;  // Allow
    }

    Error http_command_handler(const char* value, AuthenticationLevel auth_level, Channel& out) {
        return HttpCommand::execute(value, auth_level, out);
    }

    Error http_settings_load_handler(const char* value, AuthenticationLevel auth_level, Channel& out) {
        HttpCommand::load_tokens();
        return Error::Ok;
    }

    // Module for registering the HTTP command during system initialization
    class HttpCommandModule : public Module {
    public:
        explicit HttpCommandModule(const char* name) : Module(name) {}

        void init() override {
            new UserCommand("HCMD", "HTTP/Command", http_command_handler, http_state_check, WG);
            new UserCommand("HSL", "HTTP/Settings/Load", http_settings_load_handler, anyState, WA);
            HttpCommand::load_tokens();
            log_info("HTTP command registered");
        }
    };

    // Register module with init_priority to ensure it runs after core initialization
    ModuleFactory::InstanceBuilder<HttpCommandModule> http_command_module __attribute__((init_priority(110))) ("http_command", true);

    // ============================================================================
    // Main execute function
    // ============================================================================

    Error HttpCommand::execute(const char* value, AuthenticationLevel auth_level, Channel& out) {
        // Check for command substitution (@commandname)
        std::string_view command_value = value ? value : std::string_view();
        std::string      command_storage;
        if (!command_value.empty() && command_value[0] == '@') {
            std::string command_name(command_value.substr(1));
            bool        found = false;
            {
                std::lock_guard<std::mutex> lock(_mutex);
                auto                        it = _commands.find(command_name);
                if (it != _commands.end()) {
                    command_storage = it->second;
                    found           = true;
                }
            }
            if (!found) {
                log_error_to(out, "HTTP: Unknown command '@" << command_name << "'");
                return Error::InvalidValue;
            }
            command_value = command_storage;
            log_debug("HTTP: Substituting command @" << command_name);
        }

        // Parse command first so we can check fail_on_error
        std::string url;
        std::string json_options;
        if (!parse_command(command_value, url, json_options)) {
            log_error_to(out, "HTTP: Invalid command format. Use: $HTTP/COMMAND=url or $HTTP/COMMAND=url{json}");
            return Error::InvalidStatement;  // Syntax errors always fail
        }

        // Build request
        HttpRequest request;
        request.url = url;

        if (!json_options.empty() && !parse_json_options(json_options, request)) {
            log_error_to(out, "HTTP: Failed to parse JSON options");
            return Error::InvalidValue;  // Syntax errors always fail
        }

        // Substitute tokens (${token_name} patterns) in URL, headers, and body
        request.url  = substitute_tokens(request.url);
        request.body = substitute_tokens(request.body);
        for (auto& header : request.headers) {
            header.second = substitute_tokens(header.second);
        }
        if (!validateRequest(request)) {
            log_error_to(out, "HTTP: Invalid request fields");
            return Error::InvalidValue;
        }

        // Variables to hold response data
        int      status_code    = 0;
        uint32_t bytes_received = 0;

        // Check network connection (runtime error - respects fail_on_error)
        if (!networkConnected()) {
            log_error_to(out, "HTTP: Network not connected");
            if (request.fail_on_error) {
                return Error::MessageFailed;
            }
            // Create empty response for no-extraction case
            status_code    = 0;
            bytes_received = 0;
            store_response_params(status_code, bytes_received);
            return Error::Ok;
        }

        // Warn if in Cycle state
        if (state_is(State::Cycle)) {
            log_warn_to(out, "HTTP: Request during active motion may cause buffer underrun");
        }

        // Execute request
        Error result = execute_request(request, status_code, bytes_received, out);

        // Store response in parameters
        store_response_params(status_code, bytes_received);

        if (result == Error::Ok) {
            log_info_to(out, "HTTP: " << status_code);
        }

        // If fail_on_error is false, convert errors to Ok
        if (result != Error::Ok && !request.fail_on_error) {
            return Error::Ok;
        }

        return result;
    }

    // ============================================================================
    // Command parsing
    // ============================================================================

    bool HttpCommand::parse_command(std::string_view value, std::string& url, std::string& json_options) {
        return parse_http_command(value, url, json_options);
    }

    // ============================================================================
    // JSON parsing using streaming parser
    // ============================================================================

    bool HttpCommand::parse_json_options(const std::string& json, HttpRequest& request) {
        JsonStreamingParser parser;
        HttpOptionsListener listener(request);
        parser.setListener(&listener);

        if (!parser.parse(json) || !parser.finish()) {
            log_error("HTTP: Invalid JSON options: " << parser.errorMessage());
            return false;
        }
        if (!listener.valid()) {
            log_error("HTTP: Invalid HTTP options");
            return false;
        }
        return true;
    }

    // ============================================================================
    // URL parsing
    // ============================================================================

    bool HttpCommand::parse_url(const std::string& url, std::string& protocol, std::string& host, uint16_t& port, std::string& path) {
        if (url.empty() || hasControlOrSpace(url)) {
            return false;
        }
        size_t protocol_end = url.find("://");
        if (protocol_end == std::string::npos) {
            return false;
        }

        protocol = url.substr(0, protocol_end);
        if (protocol != "http" && protocol != "https") {
            return false;
        }

        size_t host_start = protocol_end + 3;
        size_t path_start = url.find_first_of("/?", host_start);
        if (path_start == std::string::npos) {
            path_start = url.length();
            path       = "/";
        } else if (url[path_start] == '?') {
            path = "/" + url.substr(path_start);
        } else {
            path = url.substr(path_start);
        }

        std::string host_port = url.substr(host_start, path_start - host_start);
        if (host_port.empty()) {
            return false;
        }
        size_t port_pos = host_port.find(':');
        if (port_pos != std::string::npos) {
            if (host_port.find(':', port_pos + 1) != std::string::npos) {
                return false;
            }
            host = host_port.substr(0, port_pos);
            uint32_t parsed_port = 0;
            if (!parseUint32(host_port.substr(port_pos + 1), parsed_port) || parsed_port == 0 || parsed_port > 65535) {
                return false;
            }
            port = static_cast<uint16_t>(parsed_port);
        } else {
            host = host_port;
            port = (protocol == "https") ? 443 : 80;
        }
        if (host.empty() || host.find('@') != std::string::npos) {
            return false;
        }
        return true;
    }

    // ============================================================================
    // HTTP request execution
    // ============================================================================

    Error HttpCommand::execute_request(HttpRequest& request, int& status_code, uint32_t& bytes_received, Channel& out) {
        std::string protocol;
        std::string host;
        uint16_t    port;
        std::string path;

        if (!parse_url(request.url, protocol, host, port, path)) {
            log_error_to(out, "HTTP: Invalid URL format");
            return Error::InvalidValue;
        }

        log_debug("HTTP: " << request.method << " " << protocol << "://" << host << ":" << port << path);

        // Create client based on protocol
        NetworkClient       http_client;
        NetworkClientSecure https_client;
        NetworkClient*      client_ptr;

        bool connected = false;
        if (protocol == "https") {
            https_client.setInsecure();
            https_client.setTimeout(request.timeout_ms / 1000);
            connected  = https_client.connect(host.c_str(), port);
            client_ptr = &https_client;
        } else {
            http_client.setTimeout(request.timeout_ms / 1000);
            connected  = http_client.connect(host.c_str(), port);
            client_ptr = &http_client;
        }

        if (!connected) {
            log_error_to(out, "HTTP: Connection failed to " << host << ":" << port);
            return Error::MessageFailed;
        }

        NetworkClient& client = *client_ptr;

        // Build request
        std::string http_request;
        http_request += request.method + " " + path + " HTTP/1.1\r\n";
        http_request += "Host: " + host + "\r\n";
        http_request += "Connection: close\r\n";
        http_request += "User-Agent: P4-CNC\r\n";

        // Add custom headers
        for (const auto& header : request.headers) {
            http_request += header.first + ": " + header.second + "\r\n";
        }

        // Add body
        if (!request.body.empty()) {
            if (request.body[0] == '{') {
                http_request += "Content-Type: application/json\r\n";
            }
            http_request += "Content-Length: " + std::to_string(request.body.length()) + "\r\n";
            http_request += "\r\n";
            http_request += request.body;
        } else {
            http_request += "\r\n";
        }

        // Send request
        client.print(http_request.c_str());

        // Read response
        uint32_t start_time = millis();
        uint32_t deadline   = start_time + request.timeout_ms;
        auto responseExpired = [&]() {
            return static_cast<int32_t>(millis() - deadline) >= 0;
        };
        auto timeoutFail = [&]() {
            client.stop();
            log_error_to(out, "HTTP: Response timeout");
            return Error::AnotherInterfaceBusy;
        };
        auto readLine = [&](std::string& line, size_t maxLength) -> Error {
            line.clear();
            while (true) {
                if (responseExpired()) {
                    return timeoutFail();
                }
                if (client.available()) {
                    int c = client.read();
                    if (c < 0) {
                        continue;
                    }
                    if (c == '\n') {
                        return Error::Ok;
                    }
                    if (line.size() >= maxLength) {
                        client.stop();
                        log_error_to(out, "HTTP: Response line too long");
                        return Error::MessageFailed;
                    }
                    line.push_back(static_cast<char>(c));
                } else if (client.connected()) {
                    delay(1);
                } else {
                    return Error::Ok;
                }
            }
        };

        // Parse status line
        constexpr size_t MAX_STATUS_LINE_LENGTH = 1024;
        constexpr size_t MAX_HEADER_LINE_LENGTH = 8192;
        std::string      status_line;
        Error            lineResult = readLine(status_line, MAX_STATUS_LINE_LENGTH);
        if (lineResult != Error::Ok) {
            return lineResult;
        }
        log_debug("HTTP response: " << status_line);

        // Extract status code
        size_t space1 = status_line.find(' ');
        if (space1 != std::string::npos) {
            size_t space2 = status_line.find(' ', space1 + 1);
            if (space2 != std::string::npos) {
                uint32_t code = 0;
                if (parseUint32(status_line.substr(space1 + 1, space2 - space1 - 1), code) && code <= 999) {
                    status_code = static_cast<int>(code);
                }
            }
        }

        if (status_code == 0) {
            client.stop();
            log_error_to(out, "HTTP: Invalid response status line");
            return Error::MessageFailed;
        }

        // Skip headers
        while (client.connected() || client.available()) {
            std::string header_line;
            Error       headerResult = readLine(header_line, MAX_HEADER_LINE_LENGTH);
            if (headerResult != Error::Ok) {
                return headerResult;
            }
            if (header_line.length() <= 1) {
                break;
            }
        }

        // Stream response body, extracting values if requested and counting bytes
        bytes_received = 0;

        if (request.extract.empty()) {
            // No extraction needed - just count bytes
            while ((client.connected() || client.available())) {
                if (responseExpired()) {
                    return timeoutFail();
                }
                if (client.available()) {
                    client.read();
                    bytes_received++;
                } else if (client.connected()) {
                    if (responseExpired()) {
                        return timeoutFail();
                    }
                    delay(1);
                }
            }
        } else {
            // Extraction requested - parse JSON and extract values
            // Listener will erase found keys from request.extract in-place
            JsonStreamingParser    parser;
            ValueExtractorListener listener(request.extract, out);
            parser.setListener(&listener);
            bool parseOk = true;

            while ((client.connected() || client.available())) {
                if (responseExpired()) {
                    return timeoutFail();
                }
                if (client.available()) {
                    char c = client.read();
                    if (parseOk && !parser.parse(c)) {
                        log_warn_to(out, "HTTP: Invalid JSON response: " << parser.errorMessage());
                        parseOk = false;
                    }
                    bytes_received++;
                } else if (client.connected()) {
                    if (responseExpired()) {
                        return timeoutFail();
                    }
                    delay(1);
                }
            }
            if (parseOk && !parser.finish()) {
                log_warn_to(out, "HTTP: Invalid JSON response: " << parser.errorMessage());
                parseOk = false;
            }
            if (parseOk) {
                listener.commit();
            }

            // Report any keys that weren't found (still in request.extract)
            for (const auto& mapping : request.extract) {
                log_warn_to(out, "HTTP: Key '" << mapping.second << "' not found in response");
            }
        }

        log_debug("HTTP: Received " << bytes_received << " bytes");

        client.stop();

        if (status_code >= 200 && status_code < 300) {
            return Error::Ok;
        } else if (status_code >= 400) {
            log_warn_to(out, "HTTP: Server returned " << status_code);
            return Error::Ok;
        }

        return Error::Ok;
    }

    void HttpCommand::store_response_params(int status_code, uint32_t bytes_received) {
        set_named_param("_HTTP_STATUS", static_cast<float>(status_code));
        set_named_param("_HTTP_RESPONSE_LEN", static_cast<float>(bytes_received));
    }

}  // namespace WebUI
