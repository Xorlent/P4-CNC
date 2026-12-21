// Copyright (c) 2014 Luc Lebosse. All rights reserved.
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

#include "Platform.h"
#include "Machine/MachineConfig.h"
#include "Serial.h"    // is_realtime_command()
#include "Settings.h"  // settings_execute_line()
#include "Error.h"     // ErrorException

#include "WebUIServer.h"

#include "Driver/fluidnc_mdns.h"
#include "NetSettings.h"

// #include <StreamString.h>
#include "WSChannel.h"

#include "WebClient.h"
#include "EmbeddedWebUI.h"
#include <esp_heap_caps.h>

#include "Protocol.h"  // protocol_send_event
#include "System.h"     // inMotionState()
#include "FluidPath.h"
#include "JSONEncoder.h"

#include "HashFS.h"
#include "GcodeStorage.h"
#include "Driver/watchdog.h"  // WatchdogSuspend
#include "Driver/random.h"    // random_u32
#include <cstdio>
#include <cstring>
#include <list>
#include <algorithm>
#include <memory>
#include <freertos/FreeRTOS.h>

#include "FlashLease.h"

#include "Mime.h"  // getContentType

#include <AsyncTCP.h>
#include "UiDir.h"
#include "WebUICache.h"

// Upper bound on concurrent WebSocket clients. Each client carries a WSChannel
// (line-assembly std::string) plus an AsyncWebSocket send queue of up to
// WS_MAX_QUEUED_MESSAGES malloc'd frames, so this directly bounds WS heap use.
// AsyncWebSocket's own default (DEFAULT_MAX_WS_CLIENTS) is 8; a CNC realistically
// needs a browser plus a pendant or phone. cleanupClients() evicts the oldest
// when the count exceeds this.
#ifndef WEBUI_MAX_WS_CLIENTS
#    define WEBUI_MAX_WS_CLIENTS 4
#endif

namespace {
    struct FileListChunkState {
        enum class Phase : uint8_t { Begin, FileEntries, Footer, End, Done };

        explicit FileListChunkState(
            FluidPath root,
            std::string request_path,
            std::string response_status,
            std::string total_bytes,
            std::string used_bytes,
            uint8_t occupation_percent) :
            root_path(std::move(root)),
            path(std::move(request_path)),
            status(std::move(response_status)),
            total(std::move(total_bytes)),
            used(std::move(used_bytes)),
            percent(occupation_percent),
            encoder([this](const char* s) { pending += s; }) {}

        FileListChunkState(const FileListChunkState&) = delete;
        FileListChunkState& operator=(const FileListChunkState&) = delete;

        Phase                     phase          = Phase::Begin;
        stdfs::directory_iterator iter;
        stdfs::directory_iterator end;
        FluidPath                 root_path;
        std::string               path;
        std::string               status;
        std::string               total;
        std::string               used;
        std::string               pending;
        size_t                    pending_offset = 0;
        uint8_t                   percent        = 100;
        bool                      emit_files     = false;
        JSONencoder               encoder;
    };

    int32_t file_entry_size(const stdfs::directory_entry& dir_entry) {
        std::error_code ec;

        if (dir_entry.is_directory(ec) || ec) {
            return -1;
        }

        ec = {};
        if (!dir_entry.is_regular_file(ec) || ec) {
            return -1;
        }

        ec = {};
        auto entry_size = dir_entry.file_size(ec);
        if (ec || entry_size == static_cast<uintmax_t>(-1)) {
            return -1;
        }

        return static_cast<int32_t>(entry_size);
    }

    void advance_file_iterator(FileListChunkState& state) {
        std::error_code ec;
        state.iter.increment(ec);
        if (ec) {
            state.iter = state.end;
        }
    }

    void append_file_entry(FileListChunkState& state) {
        const auto& dir_entry = *state.iter;
        std::string name      = dir_entry.path().filename().string();
        int32_t     size      = file_entry_size(dir_entry);

        state.encoder.begin_object();
        state.encoder.member("name", name);
        state.encoder.member("shortname", name);
        state.encoder.member("size", size);
        state.encoder.member("datetime", "");
        state.encoder.end_object();
        advance_file_iterator(state);
    }

    bool advance_file_list_chunk(FileListChunkState& state) {
        switch (state.phase) {
            case FileListChunkState::Phase::Begin:
                state.encoder.begin();
                if (state.emit_files) {
                    state.encoder.begin_array("files");
                    state.phase = FileListChunkState::Phase::FileEntries;
                } else {
                    state.phase = FileListChunkState::Phase::Footer;
                }
                state.encoder.flush();
                return true;

            case FileListChunkState::Phase::FileEntries:
                if (state.iter == state.end) {
                    state.encoder.end_array();
                    state.phase = FileListChunkState::Phase::Footer;
                } else {
                    append_file_entry(state);
                }
                state.encoder.flush();
                return true;

            case FileListChunkState::Phase::Footer:
                state.encoder.member("path", state.path.c_str());
                state.encoder.member("total", state.total.c_str());
                state.encoder.member("used", state.used.c_str());
                state.encoder.member("occupation", state.percent);
                state.encoder.member("status", state.status.c_str());
                state.phase = FileListChunkState::Phase::End;
                state.encoder.flush();
                return true;

            case FileListChunkState::Phase::End:
                state.encoder.end();
                state.phase = FileListChunkState::Phase::Done;
                return true;

            case FileListChunkState::Phase::Done:
                return false;
        }

        return false;
    }

    AsyncWebServerResponse* create_file_list_response(AsyncWebServerRequest* request,
                                                      const FluidPath&          fpath,
                                                      const std::string&        path,
                                                      const std::string&        status,
                                                      bool                      list_files) {
        std::error_code ec;
        auto            space      = stdfs::space(fpath, ec);
        uint64_t        totalspace = space.capacity;
        uint64_t        usedspace  = totalspace - space.available;
        uint8_t         percent    = totalspace ? (usedspace * 100) / totalspace : 100;

        auto state = std::make_shared<FileListChunkState>(
            fpath,
            path,
            status,
            formatBytes(totalspace),
            formatBytes(usedspace),
            percent);

        if (list_files) {
            state->iter       = stdfs::directory_iterator { fpath, stdfs::directory_options::skip_permission_denied, ec };
            state->emit_files = !ec;
        }

        AsyncWebServerResponse* response = request->beginChunkedResponse(
            asyncsrv::T_application_json,
            [state](uint8_t* buffer, size_t maxLen, size_t total) mutable -> size_t {
                // Runs on async_tcp, which the task watchdog watches.  Walking a
                // directory on a slow or failing card can take a long time, and
                // rebooting mid-listing helps nobody.
                feed_watchdog();
                (void)total;

                size_t written = 0;

                while (written < maxLen) {
                    if (state->pending_offset < state->pending.length()) {
                        size_t chunk_len = std::min(maxLen - written, state->pending.length() - state->pending_offset);
                        memcpy(buffer + written, state->pending.data() + state->pending_offset, chunk_len);
                        state->pending_offset += chunk_len;
                        written += chunk_len;
                        continue;
                    }

                    state->pending.clear();
                    state->pending_offset = 0;

                    if (!advance_file_list_chunk(*state)) {
                        break;
                    }
                }

                return written;
            });
        response->addHeader(asyncsrv::T_Cache_Control, asyncsrv::T_no_cache);
        return response;
    }
}

using namespace asyncsrv;

namespace WebUI {
    // Error codes for upload
    const int ESP_ERROR_AUTHENTICATION   = 1;
    const int ESP_ERROR_FILE_CREATION    = 2;
    const int ESP_ERROR_FILE_WRITE       = 3;
    const int ESP_ERROR_UPLOAD           = 4;
    const int ESP_ERROR_NOT_ENOUGH_SPACE = 5;
    const int ESP_ERROR_UPLOAD_CANCELLED = 6;
    const int ESP_ERROR_FILE_CLOSE       = 7;

    static const char LOCATION_HEADER[] = "Location";

    namespace {
        constexpr const char* UPLOAD_PART_SUFFIX = ".webui.part";

        struct UploadState {
            FileStream*  file = nullptr;
            FluidPath    target;
            FluidPath    part;
            std::string  targetKey;
            std::string  listPath;
            UploadStatus status = UploadStatus::NONE;
            uintmax_t    budget = 0;
            uintmax_t    written = 0;
            bool         rejectedMotion   = false;
            bool         rejectedConflict = false;
            bool         rejectedUpload   = false;  // explicit error response already sent
            bool         keepPart         = false;

            UploadState* next     = nullptr;  // Pending cleanup list
            UploadState* liveNext = nullptr;  // Active/reserved target list
        };

        UploadState* pendingHead = nullptr;
        UploadState* pendingTail = nullptr;
        portMUX_TYPE pendingMux   = portMUX_INITIALIZER_UNLOCKED;

        UploadState* liveHead = nullptr;
        UploadState* liveTail = nullptr;
        portMUX_TYPE liveMux   = portMUX_INITIALIZER_UNLOCKED;

        UploadState* uploadState(AsyncWebServerRequest* request) {
            return static_cast<UploadState*>(request->_tempObject);
        }

        bool flashBlocked() {
            return inMotionState() || state_is(State::Hold);
        }

        // Reserve a target path until its UploadState is deleted.  This covers
        // both an upload that is still receiving data and one whose part file
        // is waiting for deferred cleanup.
        bool reserveUploadTarget(UploadState* state, const std::string& targetKey) {
            state->targetKey = targetKey;

            portENTER_CRITICAL(&liveMux);
            for (UploadState* p = liveHead; p; p = p->liveNext) {
                if (p->targetKey == targetKey) {
                    portEXIT_CRITICAL(&liveMux);
                    return false;
                }
            }

            state->liveNext = nullptr;
            if (liveTail) {
                liveTail->liveNext = state;
            } else {
                liveHead = state;
            }
            liveTail = state;
            portEXIT_CRITICAL(&liveMux);
            return true;
        }

        void releaseUploadTarget(UploadState* state) {
            portENTER_CRITICAL(&liveMux);
            UploadState* prev = nullptr;
            for (UploadState* p = liveHead; p; p = p->liveNext) {
                if (p == state) {
                    if (prev) {
                        prev->liveNext = p->liveNext;
                    } else {
                        liveHead = p->liveNext;
                    }
                    if (liveTail == p) {
                        liveTail = prev;
                    }
                    p->liveNext = nullptr;
                    break;
                }
                prev = p;
            }
            portEXIT_CRITICAL(&liveMux);
        }

        void deferUploadState(UploadState* state) {
            portENTER_CRITICAL(&pendingMux);
            state->next = nullptr;
            if (pendingTail) {
                pendingTail->next = state;
            } else {
                pendingHead = state;
            }
            pendingTail = state;
            portEXIT_CRITICAL(&pendingMux);
        }

        UploadState* popPendingState() {
            portENTER_CRITICAL(&pendingMux);
            auto state = pendingHead;
            if (state) {
                pendingHead = state->next;
                if (!pendingHead) {
                    pendingTail = nullptr;
                }
                state->next = nullptr;
            }
            portEXIT_CRITICAL(&pendingMux);
            return state;
        }

        // Caller must hold a FlashLease.  The lease keeps motion from
        // starting while the close is in progress, so a false return from
        // FileStream::close() is a filesystem failure, not a motion refusal.
        void closeUploadFile(UploadState* state) {
            if (!state->file) {
                return;
            }
            state->file->close();
            delete state->file;
            state->file = nullptr;
        }

        void removeUploadPart(UploadState* state) {
            if (!state->part.empty()) {
                std::error_code ec;
                stdfs::remove(state->part, ec);
            }
        }

        bool finishUpload(UploadState* state, bool removePart) {
            FlashLease lease;
            if (!lease) {
                return false;
            }

            closeUploadFile(state);
            if (removePart && !state->keepPart) {
                removeUploadPart(state);
            }
            return true;
        }

        void releaseUploadState(AsyncWebServerRequest* request, bool removePart) {
            auto state = uploadState(request);
            if (!state) {
                return;
            }

            request->_tempObject = nullptr;

            // No file and no part work: no flash operation is needed.
            if (!state->file && (!removePart || state->part.empty())) {
                releaseUploadTarget(state);
                delete state;
                return;
            }

            if (flashBlocked()) {
                deferUploadState(state);
                return;
            }

            if (!finishUpload(state, removePart)) {
                deferUploadState(state);
                return;
            }

            releaseUploadTarget(state);
            delete state;
        }

        void pollUploadCleanup() {
            if (flashBlocked()) {
                return;
            }

            auto state = popPendingState();
            if (!state) {
                return;
            }

            if (!finishUpload(state, state->status != UploadStatus::SUCCESSFUL)) {
                deferUploadState(state);
                return;
            }

            releaseUploadTarget(state);
            delete state;
        }

        FluidPath uploadPartPath(const FluidPath& target) {
            FluidPath part(target);
            part += UPLOAD_PART_SUFFIX;
            return part;
        }

        bool isUploadPartFile(const stdfs::path& path) {
            const std::string name = path.filename().string();
            const std::string suffix(UPLOAD_PART_SUFFIX);
            return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
        }

        stdfs::path uploadPartTarget(const stdfs::path& part) {
            std::string name = part.filename().string();
            name.resize(name.size() - std::string(UPLOAD_PART_SUFFIX).size());
            return part.parent_path() / name;
        }

        // Remove part files left by a reboot or power loss.  Use the volume
        // prefix directly so an unmounted SD/USB volume is skipped instead of
        // being mounted during WebUI startup.  Keep a part whose target is
        // absent: it may be the only copy after a failed final rename.
        void cleanupUploadPartFiles(const Volume& volume) {
            if (volume.prefix.empty()) {
                return;
            }
            std::error_code ec;
            stdfs::recursive_directory_iterator it { volume.prefix, stdfs::directory_options::skip_permission_denied, ec };
            stdfs::recursive_directory_iterator end;
            while (!ec && it != end) {
                std::error_code type_ec;
                if (it->is_regular_file(type_ec) && !type_ec && isUploadPartFile(it->path())) {
                    std::error_code exists_ec;
                    if (stdfs::exists(uploadPartTarget(it->path()), exists_ec) && !exists_ec) {
                        std::error_code remove_ec;
                        stdfs::remove(it->path(), remove_ec);
                    }
                }
                it.increment(ec);
            }
        }

        void disconnectUpload(AsyncWebServerRequest* request) {
            auto state = uploadState(request);
            if (!state) {
                return;
            }
            releaseUploadState(request, state->status != UploadStatus::SUCCESSFUL);
        }
    }

    bool     WebUI_Server::_setupdone            = false;
    uint16_t WebUI_Server::_port                 = 0;
    bool     WebUI_Server::_schedule_reboot      = false;
    uint32_t WebUI_Server::_schedule_reboot_time = 0;

    AsyncWebServer*            WebUI_Server::_webserver       = NULL;
    AsyncWebServer*            WebUI_Server::_websocketserver = NULL;
    AsyncHeaderFreeMiddleware* WebUI_Server::_headerFilter    = NULL;
    AsyncWebSocket*            WebUI_Server::_socket_server   = NULL;

    EnumSetting *  http_enable, *http_block_during_motion;
    IntSetting*    http_port;

    // The value of the named cookie, or empty
    std::string getCookie(AsyncWebServerRequest* request, std::string_view name) {
        if (!request->hasHeader("Cookie")) {
            return "";
        }
        std::string_view cookies = request->getHeader("Cookie")->value().c_str();
        while (!cookies.empty()) {
            auto             pos    = cookies.find(';');
            std::string_view cookie = cookies.substr(0, pos);
            while (!cookie.empty() && cookie[0] == ' ') {
                cookie.remove_prefix(1);
            }
            if (cookie.size() > name.size() && cookie[name.size()] == '=' && cookie.substr(0, name.size()) == name) {
                return std::string(cookie.substr(name.size() + 1));
            }
            if (pos == std::string_view::npos) {
                break;
            }
            cookies.remove_prefix(pos + 1);
        }
        return "";
    }

    static uint8_t* embedded_index_psram   = nullptr;
    static uint8_t* embedded_favicon_psram = nullptr;

    static void preloadEmbeddedWebUI() {
        if (!embedded_index_psram) {
            auto p = static_cast<uint8_t*>(heap_caps_malloc(embedded_webui_index_gz_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (p) {
                memcpy(p, embedded_webui_index_gz, embedded_webui_index_gz_len);
                embedded_index_psram = p;
            }
        }
        if (!embedded_favicon_psram) {
            auto p = static_cast<uint8_t*>(heap_caps_malloc(embedded_webui_favicon_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (p) {
                memcpy(p, embedded_webui_favicon, embedded_webui_favicon_len);
                embedded_favicon_psram = p;
            }
        }
    }

    static void releaseEmbeddedWebUI() {
        heap_caps_free(embedded_index_psram);
        heap_caps_free(embedded_favicon_psram);
        embedded_index_psram   = nullptr;
        embedded_favicon_psram = nullptr;
    }

    WebUI_Server::~WebUI_Server() {
        deinit();
    }

    void WebUI_Server::init() {
        http_port   = new IntSetting("HTTP Port", WEBSET, WA, "ESP121", "HTTP/Port", DEFAULT_HTTP_PORT, MIN_HTTP_PORT, MAX_HTTP_PORT);
        http_enable = new EnumSetting("HTTP Enable", WEBSET, WA, "ESP120", "HTTP/Enable", DEFAULT_HTTP_STATE, &onoffOptions);
        http_block_during_motion = new EnumSetting("Block serving HTTP content during motion",
                                                   WEBSET,
                                                   WA,
                                                   NULL,
                                                   "HTTP/BlockDuringMotion",
                                                   DEFAULT_HTTP_BLOCKED_DURING_MOTION,
                                                   &onoffOptions);
        UiDir::init();

        _setupdone = false;

        if (!networkEnabled() || !http_enable->get()) {
            return;
        }

        if (!flashBlocked()) {
            cleanupUploadPartFiles(LocalFS);
            cleanupUploadPartFiles(SDVolume);
        }

        _port = http_port->get();

        //create instance
        _webserver    = new AsyncWebServer(_port);
        _headerFilter = new AsyncHeaderFreeMiddleware();

        //here the list of headers to be recorded
        _headerFilter->keep("Accept");
        _headerFilter->keep("Accept-Encoding");
        _headerFilter->keep("Cookie");
        _headerFilter->keep("If-None-Match");
        _headerFilter->keep("User-Agent");
        // A chunked PUT under /ui has a body even with no Content-Length
        _headerFilter->keep("Transfer-Encoding");

        //For websockets we need to keep these headers, otherwise this wouldn't work!
        _headerFilter->keep("Upgrade");
        _headerFilter->keep("Connection");
        _headerFilter->keep("Sec-WebSocket-Key");
        _headerFilter->keep("Sec-WebSocket-Version");
        _headerFilter->keep("Sec-WebSocket-Protocol");
        _headerFilter->keep("Sec-WebSocket-Extensions");

        _webserver->addMiddlewares({ _headerFilter });

        // The only major difference with websockets for v2 webui vs v3 seems to be the currentID vs CURRENT_ID and activeID vs ACTIVE_ID
        // In order to only have one websocket server (for simplicity and maintability reasons) we could:
        // 1 - Send both messages types all the time
        // 2 - Don't do anything and just send v3 payloads, since at this point it seems we don't rely on this pageId mechanism anymore with
        // our async and cookie session implementation
        // 3 - Remove all of these active and current IDs altogether since again, we may have no need for this anymore
        // 4 - Potentially check for a difference in requests headers of v2 vs v3 to dynamically send the proper payload in the same handler
        // For now, I've settled with #3
        _socket_server = new AsyncWebSocket("/");
        _socket_server->onEvent(
            [](AsyncWebSocket* server, AsyncWebSocketClient* client, AwsEventType type, void* arg, uint8_t* data, size_t len) {
                WSChannels::handleEvent(server, client, type, arg, data, len);
            });

        _webserver->addHandler(_socket_server);

        //events functions
        //_web_events->onConnect(handle_onevent_connect);
        //events management
        // _webserver->addHandler(_web_events);

        //Web server handlers
        //trick to catch command line on "/" before file being processed
        _webserver->on("/", HTTP_ANY, handle_root);

        // WebUIs in HTTP/UIDir
        UiDir::addHandlers(_webserver, _socket_server);

        //Page not found handler
        _webserver->onNotFound(handle_not_found);

        //need to be there even no authentication to say to UI no authentication
        _webserver->on("/login", HTTP_ANY, handle_login);

        //web commands
        _webserver->on("/command", HTTP_ANY, handle_web_command);
        _webserver->on("/command_silent", HTTP_ANY, handle_web_command_silent);
        _webserver->on("/trace", HTTP_ANY, handle_trace);
        _webserver->on("/feedhold_reload", HTTP_ANY, handleFeedholdReload);
        _webserver->on("/cyclestart_reload", HTTP_ANY, handleCyclestartReload);
        _webserver->on("/restart_reload", HTTP_ANY, handleRestartReload);
        _webserver->on("/did_restart", HTTP_ANY, handleDidRestart);

        //LocalFS
        _webserver->on("/files", HTTP_ANY, handleFileList, LocalFSFileupload);

        //USB MSC volume management
        _webserver->on("/upload", HTTP_ANY, handle_direct_SDFileList, SDFileUpload);

        Mdns::add("_http", "_tcp", _port);

        log_info("HTTP started on port " << WebUI::http_port->get());
        //start webserver
        _webserver->begin();

        preloadEmbeddedWebUI();
        UiDir::announce();  // Tell HashFS about the WebUI directory
        HashFS::enable(true);
        HashFS::hash_all();

        _setupdone = true;
    }

    void WebUI_Server::deinit() {
        _setupdone = false;
        releaseEmbeddedWebUI();
        WebUICache::clear();
        HashFS::enable(false);

        //        SSDP.end();

        Mdns::remove("_http", "_tcp");

        if (_socket_server) {
            delete _socket_server;
            _socket_server = NULL;
        }

        if (_webserver) {
            delete _webserver;
            _webserver = NULL;
        }

        if (_websocketserver) {
            delete _websocketserver;
            _websocketserver = NULL;
        }

        if (_headerFilter) {
            delete _headerFilter;
            _headerFilter = NULL;
        }

    }

    // A WebUI under /ui that uses relative URLs for its WebSocket and
    // commands gets a uiSession cookie scoped to its own directory, so its
    // channels are separate from those of other WebUIs in the same browser.
    // Otherwise, the browser-wide sessionId cookie identifies the session.
    std::string WebUI_Server::getSessionCookie(AsyncWebServerRequest* request) {
        auto session = getCookie(request, "uiSession");
        return session.empty() ? getCookie(request, "sessionId") : session;
    }

    std::string WebUI_Server::getWebSocketSession(AsyncWebServerRequest* request, AsyncWebSocketClient* client) {
        if (request->hasParam("independent_session")) {
            return client ? getSession(client) : getSession(request->client());
        }
        return getSessionCookie(request);
    }

    // Session IDs must differ between clients, so draw them from the platform
    // entropy source rather than from rand() reseeded with the wall-clock
    // second, which gave every client that loaded a page in the same second
    // the same cookie.
    static void get_random_string(char* str, unsigned int len) {
        static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
        for (unsigned int i = 0; i < len; i++) {
            str[i] = alphabet[random_u32() % (sizeof(alphabet) - 1)];
        }
        str[len] = '\0';
    }

    // Set the browser-wide session cookie if it is missing, and for a WebUI
    // under /ui, that WebUI's own session cookie.  The explicit Path keeps
    // sessionId from defaulting to the directory of a /ui page.
    static void addSessionCookies(AsyncWebServerRequest* request, AsyncWebServerResponse* response, const char* uiName) {
        char session[17];
        if (getCookie(request, "sessionId").empty()) {
            get_random_string(session, sizeof(session) - 1);
            response->addHeader("Set-Cookie", ("sessionId=" + std::string(session) + "; Path=/").c_str(), false);
        }
        if (uiName && getCookie(request, "uiSession").empty()) {
            get_random_string(session, sizeof(session) - 1);
            response->addHeader("Set-Cookie", ("uiSession=" + std::string(session) + "; Path=/ui/" + uiName + "/").c_str(), false);
        }
    }

    // Send a file, either the specified path or path.gz
    bool WebUI_Server::myStreamFile(AsyncWebServerRequest* request,
                                    const char*            path,
                                    bool                   download,
                                    bool                   setSession,
                                    const char*            uiName,
                                    std::function<void()>  onDone) {
        if (onDone) {
            // Whatever is sent - a file, a 304, a refusal - or the caller's
            // reply if this returns false.  A file response replaces it below.
            request->onDisconnect(onDone);
        }
        bool acceptGz = false;
        if (request->hasHeader("Accept-Encoding")) {
            auto encodings = std::string(request->getHeader("Accept-Encoding")->value().c_str());
            if (encodings.find("gzip") != std::string::npos) {
                acceptGz = true;
            }
        }

        std::string hash;

        // If you load or reload WebUI while a program is running, there is a high
        // risk of stalling the motion because serving a file from
        // the local FLASH filesystem takes away a lot of CPU cycles.  If we get
        // a request for a file when running, reject it to preserve the motion
        // integrity.
        // This can make it hard to debug ISR IRAM problems, because the easiest
        // way to trigger such problems is to refresh WebUI during motion.
        if (http_block_during_motion->get() && (inMotionState() || state_is(State::Hold))) {
            // Check to see if we have a cached hash of the file that can be retrieved without accessing FLASH.
            // Use the canonical name rather than a FluidPath, whose constructor would mount the USB volume.
            std::filesystem::path cpath { FluidPath::canonPath(path, LocalFS) };
            hash = HashFS::hash(cpath, true);
            if (!hash.length() && acceptGz) {
                std::filesystem::path gzpath(cpath);
                gzpath += ".gz";
                hash = HashFS::hash(gzpath, true);
            }

            if (hash.length() && request->hasHeader("If-None-Match") &&
                std::string(request->getHeader("If-None-Match")->value().c_str()) == hash) {
                request->send(304);
                return true;
            }

            WebUI_Server::handleReloadBlocked(request);
            return true;
        }

        std::error_code ec;
        FluidPath       fpath { path, LocalFS, ec };
        if (ec) {
            return false;
        }

        // Check for browser cache match
        hash = HashFS::hash(fpath);
        if (!hash.length() && acceptGz) {
            std::filesystem::path gzpath(fpath);
            gzpath += ".gz";
            hash = HashFS::hash(gzpath);
        }
        if (hash.length() && request->hasHeader("If-None-Match") &&
            std::string(request->getHeader("If-None-Match")->value().c_str()) == hash) {
            AsyncWebServerResponse* response = request->beginResponse(304);
            if (setSession) {
                addSessionCookies(request, response, uiName);
            }
            request->send(response);
            return true;
        }

        const std::string fpathString = fpath.string();
        bool              cachedGzip  = fpathString.size() >= 3 && fpathString.compare(fpathString.size() - 3, 3, ".gz") == 0;
        std::shared_ptr<const WebUICache::Entry> cached;
        if (acceptGz) {
            FluidPath gzpath = fpath;
            gzpath += ".gz";
            cached = WebUICache::get(gzpath);
            if (cached) {
                cachedGzip = true;
            }
        }
        if (!cached) {
            cached = WebUICache::get(fpath);
        }
        if (cached) {
            AsyncWebServerResponse* response = request->beginResponse(
                getContentType(path), cached->size, [cached, request](uint8_t* buffer, size_t maxLen, size_t total) -> size_t {
                    if (request->method() != HTTP_GET || total >= cached->size) {
                        return 0;
                    }
                    size_t bytes = std::min(cached->size - total, maxLen);
                    memcpy(buffer, cached->data + total, bytes);
                    return bytes;
                });
            if (onDone) {
                request->onDisconnect(onDone);
            }
            if (setSession) {
                addSessionCookies(request, response, uiName);
            }
            if (download) {
                response->addHeader("Content-Disposition", "attachment");
            }
            if (hash.length()) {
                response->addHeader("ETag", hash.c_str());
            }
            if (cachedGzip) {
                response->addHeader(T_Content_Encoding, T_gzip);
            }
            response->addHeader("X-WebUI-Cache", "psram");
            request->send(response);
            return true;
        }

        bool        isGzip = false;
        FileStream* file   = NULL;
        try {
            file = new FileStream(fpath, "r");
        } catch (const ErrorException& err) {
            if (acceptGz) {
                try {
                    fpath += ".gz";
                    file   = new FileStream(fpath, "r");
                    isGzip = true;
                } catch (const ErrorException& err) {}
            }
        }
        if (!file) {
            log_debug(path << " not found");
            return false;
        }

        AsyncWebServerResponse* response = request->beginResponse(
            getContentType(path), file->size(), [file, request](uint8_t* buffer, size_t maxLen, size_t total) mutable -> size_t {
                if (!file) {
                    request->client()->close();
                    return 0;  //RESPONSE_TRY_AGAIN; // This only works for ChunkedResponse
                }
                feed_watchdog();
                if (total >= file->size() || request->method() != HTTP_GET) {
                    file = nullptr;
                    return 0;
                }
                size_t bytes  = min(file->size() - total, maxLen);
                int    actual = file->read(buffer, bytes);  // return 0 even when no bytes were loaded
                if (actual == 0 || (actual + total) >= file->size()) {
                    file = nullptr;
                }
                return actual;  // Return actual bytes read, not requested bytes
            });

        request->onDisconnect([file, onDone]() {
            delete file;
            if (onDone) {
                onDone();
            }
        });

        if (setSession) {
            addSessionCookies(request, response, uiName);
        }
        if (download) {
            response->addHeader("Content-Disposition", "attachment");
        }
        if (hash.length()) {
            response->addHeader("ETag", hash.c_str());
        }
        // content length is set automatically
        // response->setContentLength(file->size());
        if (isGzip) {
            response->addHeader(T_Content_Encoding, T_gzip);
        }
        request->send(response);

        return true;
    }
    void WebUI_Server::sendWithOurAddress(AsyncWebServerRequest* request, const char* content, uint16_t code) {
        std::string ipstr = webServerIp();
        if (_port != 80) {
            ipstr += ":";
            ipstr += std::to_string(_port);
        }

        std::string scontent(content);
        replace_string_in_place(scontent, "$WEB_ADDRESS$", ipstr);
        replace_string_in_place(scontent, "$QUERY$", request->url().c_str());
        request->send(code, "text/html", scontent.c_str());
    }

    // Captive Portal Page for use in AP mode
    const char PAGE_CAPTIVE[] =
        "<HTML>\n<HEAD>\n<title>Captive Portal</title> \n</HEAD>\n<BODY>\n<CENTER>Captive Portal page : $QUERY$- you will be "
        "redirected...\n<BR><BR>\nif not redirected, <a href='http://$WEB_ADDRESS$'>click here</a>\n<BR><BR>\n<PROGRESS name='prg' "
        "id='prg'></PROGRESS>\n\n<script>\nvar i = 0; \nvar x = document.getElementById(\"prg\"); \nx.max=5; \nvar "
        "interval=setInterval(function(){\ni=i+1; \nvar x = document.getElementById(\"prg\"); \nx.value=i; \nif (i>5) "
        "\n{\nclearInterval(interval);\nwindow.location.href='/';\n}\n},1000);\n</script>\n</CENTER>\n</BODY>\n</HTML>\n\n";

    void WebUI_Server::sendCaptivePortal(AsyncWebServerRequest* request) {
        sendWithOurAddress(request, PAGE_CAPTIVE, 200);
    }

    //Default 404 page that is sent when a request cannot be satisfied
    const char PAGE_404[] =
        "<HTML>\n<HEAD>\n<title>Redirecting...</title> \n</HEAD>\n<BODY>\n<CENTER>Unknown page : $QUERY$- you will be "
        "redirected...\n<BR><BR>\nif not redirected, <a href='http://$WEB_ADDRESS$'>click here</a>\n<BR><BR>\n<PROGRESS name='prg' "
        "id='prg'></PROGRESS>\n\n<script>\nvar i = 0; \nvar x = document.getElementById(\"prg\"); \nx.max=5; \nvar "
        "interval=setInterval(function(){\ni=i+1; \nvar x = document.getElementById(\"prg\"); \nx.value=i; \nif (i>5) "
        "\n{\nclearInterval(interval);\nwindow.location.href='/';\n}\n},1000);\n</script>\n</CENTER>\n</BODY>\n</HTML>\n\n";

    void WebUI_Server::send404Page(AsyncWebServerRequest* request) {
        sendWithOurAddress(request, PAGE_404, 404);
    }

    static void sendEmbeddedFavicon(AsyncWebServerRequest* request) {
        const uint8_t* data = embedded_favicon_psram ? embedded_favicon_psram : embedded_webui_favicon;
        AsyncWebServerResponse* response = request->beginResponse(200, "image/x-icon", data, embedded_webui_favicon_len);
        response->addHeader("Cache-Control", "max-age=86400");
        request->send(response);
    }

    void WebUI_Server::handle_root(AsyncWebServerRequest* request) {
        log_info("WebUI: Request from " << request->client()->remoteIP());
        auto session = getSessionCookie(request);
        if (!session.empty()) {
            WSChannels::closeSessionChannels(session);
        }
        if (request->hasHeader("If-None-Match") &&
            std::string(request->getHeader("If-None-Match")->value().c_str()) == embedded_webui_etag) {
            request->send(304);
            return;
        }
        const uint8_t* data = embedded_index_psram ? embedded_index_psram : embedded_webui_index_gz;
        AsyncWebServerResponse* response =
            request->beginResponse(200, "text/html", data, embedded_webui_index_gz_len);
        response->addHeader(T_Content_Encoding, T_gzip);
        response->addHeader(T_Cache_Control, T_no_cache);
        response->addHeader("ETag", embedded_webui_etag);
        response->addHeader("X-WebUI-Cache", embedded_index_psram ? "embedded-psram" : "embedded");
        addSessionCookies(request, response, nullptr);
        request->send(response);
    }

    void WebUI_Server::handle_trace(AsyncWebServerRequest* request) {
        std::string msg;
        if (request->hasParam("msg")) {
            msg = request->getParam("msg")->value().c_str();
        }
        std::printf("[WEBUI_BROWSER] session=%s pageid=%lu msg=%s\n",
                    getSessionCookie(request).c_str(),
                    (unsigned long)getPageid(request),
                    msg.c_str());
        request->send(200, "text/plain", "");
    }

    // Handle filenames and other things that are not explicitly registered
    void WebUI_Server::handle_not_found(AsyncWebServerRequest* request) {
        if (request->url() == "/favicon.ico") {
            sendEmbeddedFavicon(request);
            return;
        }
        const char* upgrade    = request->hasHeader("Upgrade") ? request->getHeader("Upgrade")->value().c_str() : "";
        const char* connection = request->hasHeader("Connection") ? request->getHeader("Connection")->value().c_str() : "";
        const char* protocol =
            request->hasHeader("Sec-WebSocket-Protocol") ? request->getHeader("Sec-WebSocket-Protocol")->value().c_str() : "";
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            request->redirect("/");
            //_webserver->client().stop();
            return;
        }

        std::string path(request->url().c_str());  //request->urlDecode(request->url()).c_str());
        if (path.rfind("/api/", 0) == 0) {
            request->send(404);
            return;
        }

        // Download a file.  The true forces a download instead of displaying the file
        if (myStreamFile(request, path.c_str(), true)) {
            return;
        }

        // This lets the user customize the not-found page by
        // putting a "404.htm" file on the local filesystem
        if (myStreamFile(request, "404.htm")) {
            return;
        }

        send404Page(request);
    }

    // WebUI sends a PAGEID arg to identify the websocket it is using
    uint32_t WebUI_Server::getPageid(AsyncWebServerRequest* request) {
        if (request->hasParam("PAGEID")) {
            return request->getParam("PAGEID")->value().toInt();
        }
        return 0;  // ID 0 means none
    }

    void WebUI_Server::synchronousCommand(
        AsyncWebServerRequest* request, const char* cmd, bool silent, AuthenticationLevel auth_level, bool allowedInMotion) {
        // Can we do this with async?
        if (http_block_during_motion->get() && (inMotionState() || state_is(State::Hold)) && !allowedInMotion) {  // ESP800 is to allow a cached paged reload on webui3
            request->send(503, "text/plain", "Try again when not moving\n");
            return;
        }
        char line[256];
        size_t cmd_len = strlen(cmd);
        // A channel line holds at most maxLine-1 data bytes plus its
        // terminator.  WebClient appends LF, so a 255-byte command would fill
        // the channel line limit and be discarded without an ack.
        if (cmd_len >= Channel::maxLine) {
            request->send(400, "text/plain", "Command too long\n");
            return;
        }
        memcpy(line, cmd, cmd_len + 1);
        AsyncWebServerResponse* response;
        if (request->method() == HTTP_GET) {
            size_t     bufferLength = strncmp(line, "[ESP400]", 8) == 0 ? WebClient::ESP400_BUFLEN : WebClient::DEFAULT_BUFLEN;
            WebClient* webClient    = new WebClient(bufferLength);
            webClient->attachWS(silent);
            webClient->deliverCommand(line);
            // Registered like any other channel; the polling task picks up the
            // queued command line and runs it through execute_line().
            allChannels.registration(webClient);
            response = request->beginChunkedResponse("", [webClient, request](uint8_t* buffer, size_t maxLen, size_t total) mutable -> size_t {
                // The method can change before the end... not good
                //if(request->method() != HTTP_GET)
                //    return 0;
                auto ret = webClient->copyBufferSafe(buffer, maxLen, total);
                return ret;
            });
            // onDisconnect MUST always happen, otherwise commands being processed will wait indefinitly to be read
            // by the callback that may never happen if the client is dead
            // We rely on AsyncWebServer to take care of that
            request->onDisconnect([webClient]() {
                webClient->detachWS();
                // Should not delete here, kill() takes care of that once no refs remain
                if (!allChannels.kill(webClient)) {
                    log_error("Could not queue HTTP command channel for deletion, leaking it");
                }
            });
        } else
            response = request->beginResponse(200, "", "");
        response->addHeader(T_Cache_Control, T_no_cache);
        request->send(response);
        return;
    }

    std::string getSession(AsyncClient* client) {
        if (!client) {
            return "";
        }
        return (std::to_string((uint32_t)IPAddress(client->getRemoteAddress())) + ":" + std::to_string(client->getRemotePort()));
    }
    std::string getSession(AsyncWebSocketClient* client) {
        if (!client) {
            return "";
        }
        return (std::to_string((uint32_t)client->remoteIP()) + ":" + std::to_string(client->remotePort()));
    }
    void WebUI_Server::websocketCommand(AsyncWebServerRequest* request, const char* cmd, uint32_t pageid, AuthenticationLevel auth_level) {
        if (auth_level == AuthenticationLevel::LEVEL_GUEST) {
            request->send(401, "text/plain", "Authentication failed\n");
            return;
        }
        std::string session = getSessionCookie(request);
        bool hasError = WSChannels::runGCode(pageid, cmd, session);
        request->send(hasError ? 500 : 200, "text/plain", hasError ? "WebSocket dead" : "");
    }

    bool WebUI_Server::isAllowedInMotion(String cmd) {
        if (cmd.startsWith("[ESP800]"))
            return true;

        return false;
    }
    void WebUI_Server::_handle_web_command(AsyncWebServerRequest* request, bool silent) {
        AuthenticationLevel auth_level = is_authenticated();
        if (request->hasParam("cmd") || request->hasParam("commandText")) {
            String cmd;
            if (request->hasParam("cmd"))
                cmd = request->getParam("cmd")->value();
            else
                cmd = request->getParam("commandText")->value();
            // [ESPXXX] commands expect data in the HTTP response
            String cmdUpper = cmd;
            cmdUpper.toUpperCase();
            if (cmdUpper.startsWith("[ESP") || cmdUpper.startsWith("$/")) {
                synchronousCommand(request, cmd.c_str(), silent, auth_level, isAllowedInMotion(cmdUpper));
            } else {
                websocketCommand(request, cmd.c_str(), getPageid(request), auth_level);
            }
            return;
        }
        if (request->hasParam("plain")) {
            synchronousCommand(request, request->getParam("plain")->value().c_str(), silent, auth_level);
            return;
        }
        request->send(500, "text/plain", "Invalid command");
    }

    //login status check
    void WebUI_Server::handle_login(AsyncWebServerRequest* request) {
        sendAuth(request, "Ok", "admin", "");
    }

    // This page is used when you try to reload WebUI during motion,
    // to avoid interrupting that motion.  It lets you wait until
    // motion is finished.
    void WebUI_Server::handleReloadBlocked(AsyncWebServerRequest* request) {
        request->send(503,
                      "text/html",
                      "<!DOCTYPE html><html><body>"
                      "<h3>Cannot load WebUI while GCode Program is Running</h3>"

                      "<button onclick='window.location.replace(\"/feedhold_reload\")'>Pause</button>"
                      "&nbsp;Pause the GCode program with feedhold<br><br>"

                      "<button onclick='window.location.replace(\"/restart_reload\")'>Stop</button>"
                      "&nbsp;Stop the GCode Program with reset<br><br>"

                      "<button onclick='window.location.reload()'>Reload WebUI</button>"
                      "&nbsp;(You must first stop the GCode program or wait for it to finish)<br><br>"

                      "</body></html>");
    }
    void WebUI_Server::handleDidRestart(AsyncWebServerRequest* request) {
        request->send(503,
                      "text/html",
                      "<!DOCTYPE html><html><body>"
                      "<h3>GCode Program has been stopped</h3>"
                      "<button onclick='window.location.replace(\"/\")'>Reload WebUI</button>"
                      "</body></html>");
    }
    // This page issues a feedhold to pause the motion then retries the WebUI reload
    void WebUI_Server::handleFeedholdReload(AsyncWebServerRequest* request) {
        protocol_send_event(&feedHoldEvent);
        //        delay(100);
        //        delay(100);
        // Go to the main page
        request->redirect("/");
    }
    // This page issues a feedhold to pause the motion then retries the WebUI reload
    void WebUI_Server::handleCyclestartReload(AsyncWebServerRequest* request) {
        protocol_send_event(&cycleStartEvent);
        //        delay(100);
        //        delay(100);
        // Go to the main page
        request->redirect("/");
    }
    // This page issues a feedhold to pause the motion then retries the WebUI reload
    void WebUI_Server::handleRestartReload(AsyncWebServerRequest* request) {
        protocol_send_event(&rtResetEvent);
        //        delay(100);
        //        delay(100);
        // Go to the main page
        request->redirect("/did_restart");
    }

    // push error code and message to websocket.  Used by upload code
    void WebUI_Server::pushError(AsyncWebServerRequest* request, uint16_t code, const char* st, int32_t web_error, uint16_t timeout) {
        if (_socket_server && st) {
            std::string s("ERROR:");
            s += std::to_string(code) + ":";
            s += st;

            WSChannels::sendError(getPageid(request), st, getSessionCookie(request));

            if (web_error != 0 && request) {
                request->send(web_error, "text/xml", st);
            }
        }
    }

    //abort reception of packages
    void WebUI_Server::cancelUpload(AsyncWebServerRequest* request) {
        request->client()->close();
        delay(100);
    }

    // WebUI sends a part's size as path + name + "S", but a part's filename can
    // arrive without the directory, which is given separately in the "path"
    // field.  Put it back from there, or the size is never found - which skips
    // the up-front free-space check - and the file lands in the root.  A name
    // that already starts with "/" is used as-is.
    static std::string uploadFullName(AsyncWebServerRequest* request, const String& filename) {
        if (filename.startsWith("/") || !request->hasParam("path", true)) {
            return filename.c_str();
        }
        std::string fullname(request->getParam("path", true)->value().c_str());
        if (fullname.empty() || fullname.back() != '/') {
            fullname += '/';
        }
        return fullname + filename.c_str();
    }

    // ESP3D-WEBUI and WebUI-mm's file manager send the size as path + name + "S";
    // WebUI-mm's extension upload sends it as name + "S" with no path.  Try the
    // full name first, then the bare one.  0 means no size was declared.
    // strtoull rather than String::toInt(), which stops at 2 GiB.
    static uintmax_t uploadFileSize(AsyncWebServerRequest* request, const std::string& fullname, const String& filename) {
        for (const std::string& name : { fullname, std::string(filename.c_str()) }) {
            std::string sizeargname = name + "S";
            if (request->hasParam(sizeargname.c_str(), true)) {
                return strtoull(request->getParam(sizeargname.c_str(), true)->value().c_str(), nullptr, 10);
            }
        }
        return 0;
    }

    //LocalFS files uploader handle
    void WebUI_Server::fileUpload(
        AsyncWebServerRequest* request, const Volume& fs, String filename, size_t index, uint8_t* data, size_t len, bool final) {
        std::string fullname = uploadFullName(request, filename);
        if (!index) {
            if (uploadState(request)) {
                releaseUploadState(request, true);
            }
            uploadStart(request, fullname.c_str(), uploadFileSize(request, fullname, filename), fs);
        }

        auto state = uploadState(request);
        if (!state) {
            request->send(500, "text/plain", "Upload state unavailable\n");
            return;
        }

        if (state->status == UploadStatus::ONGOING) {
            uploadWrite(request, data, len);
            if (final && state->status == UploadStatus::ONGOING) {
                uploadEnd(request, uploadFileSize(request, fullname, filename));
            }
        }

        uploadCheck(request);
    }

    void WebUI_Server::sendJSON(AsyncWebServerRequest* request, uint16_t code, const char* s) {
        AsyncWebServerResponse* response = request->beginResponse(code, T_application_json, s);
        response->addHeader(T_Cache_Control, T_no_cache);
        request->send(response);
    }

    void WebUI_Server::sendAuth(AsyncWebServerRequest* request, const char* status, const char* level, const char* user) {
        AsyncResponseStream* response = request->beginResponseStream(T_application_json);
        response->setCode(200);
        response->addHeader(T_Cache_Control, T_no_cache);

        JSONencoder j([response](const char* s) { response->print(s); });
        j.begin();
        j.member("status", status);
        if (*level != '\0') {
            j.member("authentication_lvl", level);
        }
        if (*user != '\0') {
            j.member("user", user);
        }
        j.end();
        request->send(response);
    }

    void WebUI_Server::sendStatus(AsyncWebServerRequest* request, uint16_t code, const char* status) {
        AsyncResponseStream* response = request->beginResponseStream(T_application_json);
        response->setCode(code);
        response->addHeader(T_Cache_Control, T_no_cache);

        JSONencoder j([response](const char* s) { response->print(s); });
        j.begin();
        j.member("status", status);
        j.end();
        request->send(response);
    }

    void WebUI_Server::sendAuthFailed(AsyncWebServerRequest* request) {
        sendStatus(request, 401, "Authentication failed");
    }

    void WebUI_Server::LocalFSFileupload(AsyncWebServerRequest* request, String filename, size_t index, uint8_t* data, size_t len, bool final) {
        fileUpload(request, LocalFS, filename, index, data, len, final);
    }
    void WebUI_Server::SDFileUpload(AsyncWebServerRequest* request, String filename, size_t index, uint8_t* data, size_t len, bool final) {
        fileUpload(request, SDVolume, filename, index, data, len, final);
    }

    void WebUI_Server::handleFileOps(
        AsyncWebServerRequest* request, const Volume& fs, const std::string* uploadPath, bool uploadFailed) {
        //this is only for admin and user
        if (is_authenticated() == AuthenticationLevel::LEVEL_GUEST) {
            sendAuthFailed(request);
            return;
        }

        std::error_code ec;

        std::string path("");
        std::string sstatus("Ok");
        if (uploadFailed) {
            sstatus = "Upload failed";
        }
        bool     list_files = true;

        //get current path
        if (request->hasParam("path")) {
            path += request->getParam("path")->value().c_str();
        } else if (uploadPath && !uploadPath->empty()) {
            // If no path parameter but we have a stored upload path, use it
            path = *uploadPath;
        }

        if (!path.empty()) {
            // path.trim();
            replace_string_in_place(path, "//", "/");
            if (path[path.length() - 1] == '/') {
                path = path.substr(0, path.length() - 1);
            }
            if (path.length() && path[0] == '/') {
                path = path.substr(1);
            }
        }

        // Mounting happens here, and a card that cannot be read - failing, or
        // formatted as exFAT, which this build of FATFS does not support - can
        // take a long time to give up.  This runs on the watchdog-watched
        // async_tcp task, so an unreadable card used to reboot the controller
        // repeatedly instead of simply reporting that there is no usable card.
        feed_watchdog();
        FluidPath fpath { path, fs, ec };
        feed_watchdog();
        if (ec) {
            sendJSON(request, 200, "{\"status\":\"No USB drive\"}");
            return;
        }

        // Handle deletions and directory creation
        if (request->hasParam("action") && request->hasParam("filename")) {
            if (flashBlocked()) {
                sendJSON(request, 503, "{\"status\":\"Try again when not moving\"}");
                return;
            }

            // Hold the flash lease across metadata changes and their HashFS
            // updates.  The file list itself is read after this scope.
            FlashLease lease;
            if (!lease) {
                sendJSON(request, 503, "{\"status\":\"Try again when not moving\"}");
                return;
            }

            std::string action(request->getParam("action")->value().c_str());
            std::string filename = std::string(request->getParam("filename")->value().c_str());
            if (action == "delete") {
                if (stdfs::remove(fpath / filename, ec)) {
                    sstatus = filename + " deleted";
                    HashFS::delete_file(fpath / filename);
                    WebUICache::invalidate((fpath / filename).string());
                } else {
                    sstatus = "Cannot delete ";
                    sstatus += filename + " " + ec.message();
                }
            } else if (action == "deletedir") {
                stdfs::path dirpath { fpath / filename };
                log_debug("Deleting directory " << dirpath.string().c_str());
                size_t count;
                {
                    // remove_all walks the whole tree with no place to feed the
                    // watchdog, and this runs on the watched async_tcp task.
                    WatchdogSuspend wdt_off;
                    count = stdfs::remove_all(dirpath, ec);
                }
                if (count > 0) {
                    sstatus = filename + " deleted";
                    HashFS::delete_file(dirpath);
                    WebUICache::clear();
                } else {
                    log_debug("remove_all returned " << count);
                    sstatus = "Cannot delete ";
                    sstatus += filename + " " + ec.message();
                }
            } else if (action == "createdir") {
                // Parents too, so that a WebUI can be added before
                // HTTP/UIDir itself exists
                if (stdfs::create_directories(fpath / filename, ec)) {
                    sstatus = filename + " created";
                    HashFS::report_change();
                } else {
                    sstatus = "Cannot create ";
                    sstatus += filename + " " + ec.message();
                }
            } else if (action == "rename") {
                if (!request->hasParam("newname")) {
                    sstatus = "Missing new filename";
                } else {
                    std::string newname = std::string(request->getParam("newname")->value().c_str());
                    if (GcodeStorage::isLocalGCode(fs, newname)) {
                        sstatus = "G-code files must be stored on USB /sd";
                        request->send(create_file_list_response(request, fpath, path, sstatus, false));
                        return;
                    }
                    std::filesystem::rename(fpath / filename, fpath / newname, ec);
                    if (ec) {
                        sstatus = "Cannot rename ";
                        sstatus += filename + " " + ec.message();
                    } else {
                        sstatus = filename + " renamed to " + newname;
                        HashFS::rename_file(fpath / filename, fpath / newname);
                        WebUICache::invalidate((fpath / filename).string());
                        WebUICache::invalidate((fpath / newname).string());
                    }
                }
            }
        }

        //check if no need build file list
        if (request->hasParam("dontlist") && request->getParam("dontlist")->value() == "yes") {
            list_files = false;
        }

        request->send(create_file_list_response(request, fpath, path, sstatus, list_files));
    }

    void WebUI_Server::handle_direct_SDFileList(AsyncWebServerRequest* request) {
        if (rejectConflictUpload(request)) {
            return;
        }
        if (rejectMotionUpload(request)) {
            return;
        }
        if (flashBlocked()) {
            request->send(503, "text/plain", "Try again when not moving\n");
            releaseUploadState(request, true);
            return;
        }
        auto state = uploadState(request);
        if (state && state->status != UploadStatus::SUCCESSFUL) {
            if (state->status != UploadStatus::CANCELLED && !state->rejectedUpload) {
                cancelUpload(request);
            }
            releaseUploadState(request, true);
            return;
        }
        const std::string* uploadPath = state ? &state->listPath : nullptr;
        handleFileOps(request, SDVolume, uploadPath, false);
        releaseUploadState(request, false);
    }
    void WebUI_Server::handleFileList(AsyncWebServerRequest* request) {
        if (rejectConflictUpload(request)) {
            return;
        }
        if (rejectMotionUpload(request)) {
            return;
        }
        if (flashBlocked()) {
            request->send(503, "text/plain", "Try again when not moving\n");
            releaseUploadState(request, true);
            return;
        }
        auto state = uploadState(request);
        if (state && state->status != UploadStatus::SUCCESSFUL) {
            if (state->status != UploadStatus::CANCELLED && !state->rejectedUpload) {
                cancelUpload(request);
            }
            releaseUploadState(request, true);
            return;
        }
        const std::string* uploadPath = state ? &state->listPath : nullptr;
        handleFileOps(request, LocalFS, uploadPath, false);
        releaseUploadState(request, false);
    }

    bool WebUI_Server::rejectConflictUpload(AsyncWebServerRequest* request) {
        auto state = uploadState(request);
        if (!state || !state->rejectedConflict) {
            return false;
        }
        request->send(409, "text/plain", "Upload already in progress\n");
        releaseUploadState(request, true);
        return true;
    }

    bool WebUI_Server::rejectMotionUpload(AsyncWebServerRequest* request) {
        auto state = uploadState(request);
        if (!state || !state->rejectedMotion) {
            return false;
        }
        request->send(503, "text/plain", "Try again when not moving\n");
        releaseUploadState(request, true);
        return true;
    }

    // File upload
    void WebUI_Server::uploadStart(AsyncWebServerRequest* request, const char* filename, uintmax_t filesize, const Volume& fs) {
        auto state = uploadState(request);
        if (!state) {
            state                = new UploadState();
            request->_tempObject = state;
            request->onDisconnect([request]() { disconnectUpload(request); });
        }

        if (flashBlocked()) {
            state->status         = UploadStatus::FAILED;
            state->rejectedMotion = true;
            log_info("Upload rejected - motion active");
            return;
        }

        // A previous aborted upload may still own a stale part file.  Try one
        // pending cleanup now so this upload can reclaim the same target name.
        pollUploadCleanup();

        if (GcodeStorage::isLocalGCode(fs, filename)) {
            state->status         = UploadStatus::FAILED;
            state->rejectedUpload = true;
            log_info("Upload rejected - G-code requires USB storage");
            pushError(request, ESP_ERROR_FILE_CREATION, "Upload rejected, G-code files require USB storage");
            return;
        }

        // Hold a flash lease across stale-part removal and file creation.
        FlashLease lease;
        if (!lease) {
            state->status         = UploadStatus::FAILED;
            state->rejectedMotion = true;
            log_info("Upload rejected - motion active");
            return;
        }

        std::error_code ec;
        FluidPath       fpath { filename, fs, ec };
        if (ec) {
            state->status         = UploadStatus::FAILED;
            state->rejectedUpload = true;
            log_info("Upload filesystem inaccessible");
            pushError(request, ESP_ERROR_FILE_CREATION, "Upload rejected, USB drive unavailable");
            return;
        }

        // Reserve the resolved target before touching its part file.  A second
        // upload of the same filename is rejected until this state is deleted.
        if (!reserveUploadTarget(state, fpath.string())) {
            state->status           = UploadStatus::FAILED;
            state->rejectedConflict = true;
            log_info("Upload rejected - target already active");
            return;
        }

        state->target = fpath;
        state->part   = uploadPartPath(fpath);

        // Store the directory path of the uploaded file for later listing
        stdfs::path filepath(filename);
        state->listPath = filepath.parent_path().string();
        if (state->listPath == ".") {
            state->listPath = "";  // Root directory
        }

        // LittleFS needs blocks beyond the file's own size for metadata and
        // copy-on-write, so "available" overstates what a write can use.  Keep a
        // reserve: when littlefs does run out, the build we link panics with a
        // divide by zero in its out-of-space log message instead of returning
        // an error, taking the controller down in the middle of the upload.
        // Four blocks of 4096 bytes, the fixed LittleFS block size on ESP32
        // (one flash sector); revisit if the block size ever changes.  SD
        // runs out with an ordinary write error, so it needs no reserve.
        static constexpr size_t UPLOAD_SPACE_RESERVE = 4 * 4096;
        const size_t            reserve              = &fs == &LocalFS ? UPLOAD_SPACE_RESERVE : 0;

        // Remove a part file left by an interrupted upload of this target
        // before measuring the space available to the new upload.
        std::error_code remove_ec;
        stdfs::remove(state->part, remove_ec);
        if (remove_ec) {
            state->status = UploadStatus::FAILED;
            log_info("Upload cannot remove stale part file");
            pushError(request, ESP_ERROR_FILE_CREATION, "Upload rejected, cannot prepare file");
            return;
        }

        // The old target is kept until the new part file is complete, so the
        // upload needs space for the part without reclaiming the old target.
        auto space = stdfs::space(state->part, ec);
        if (ec) {
            state->status = UploadStatus::FAILED;
            log_info("Upload cannot determine free space");
            pushError(request, ESP_ERROR_UPLOAD, "Upload rejected, cannot determine free space");
            return;
        }

        // Subtract the reserve rather than adding it to filesize, so a bogus
        // filesize cannot wrap past the comparison.
        if (space.available < reserve || filesize > space.available - reserve) {
            state->status = UploadStatus::FAILED;
            log_info("Upload not enough space");
            pushError(request, ESP_ERROR_NOT_ENOUGH_SPACE, "Upload rejected, not enough space");
            return;
        }

        // The budget is enforced as the data arrives (uploadWrite), so it
        // holds whether or not the client declared a size and whether or not
        // the declared size was honest.
        state->budget  = space.available - reserve;
        state->written = 0;

        try {
            state->file   = new FileStream(state->part, "w");
            state->status = UploadStatus::ONGOING;
        } catch (const ErrorException& err) {
            state->file   = nullptr;
            state->status = UploadStatus::FAILED;
            log_info("Upload failed - cannot create file");
            pushError(request, ESP_ERROR_FILE_CREATION, "File creation failed");
        }
    }

    // Chunks arrive at roughly the TCP segment size, so delaying on every one
    // costs about a millisecond per kilobyte -- seconds on a large file.
    // Bound the gap by elapsed time rather than by a chunk count: how long a
    // chunk takes to write is a property of the card, so a fixed count can run
    // arbitrarily long on a slow one, which is exactly the case this path has
    // to survive.  Time keeps the yield interval the same on any card.
    static constexpr uint32_t UPLOAD_YIELD_INTERVAL_MS = 20;

    void WebUI_Server::uploadWrite(AsyncWebServerRequest* request, uint8_t* buffer, size_t length) {
        auto state = uploadState(request);
        if (!state) {
            request->send(500, "text/plain", "Upload state unavailable\n");
            return;
        }

        if (flashBlocked()) {
            state->status         = UploadStatus::FAILED;
            state->rejectedMotion = true;
            log_info("Upload failed - motion active");
            return;  // Keep the file open for deferred cleanup.
        }

        if (!state->file || state->status != UploadStatus::ONGOING) {
            state->status = UploadStatus::FAILED;
            log_info("Upload failed - file not open");
            pushError(request, ESP_ERROR_FILE_WRITE, "File not open");
            return;
        }

        static uint32_t last_yield = 0;
        uint32_t        now        = millis();
        if ((uint32_t)(now - last_yield) >= UPLOAD_YIELD_INTERVAL_MS) {
            last_yield = now;
            delay_ms(1);
        }

        // Stop before the filesystem runs out rather than at it - on LittleFS
        // running out is a panic, not an error.
        if (state->written > state->budget || length > state->budget - state->written) {
            state->status = UploadStatus::FAILED;
            if (!finishUpload(state, true)) {
                state->rejectedMotion = true;
            }
            log_info("Upload failed - not enough space");
            pushError(request, ESP_ERROR_NOT_ENOUGH_SPACE, "Upload failed, not enough space");
            return;
        }
        //no error write post data
        if (length == state->file->write(buffer, length)) {
            state->written += length;
        } else {
            state->status = UploadStatus::FAILED;
            if (!finishUpload(state, true)) {
                state->rejectedMotion = true;
            }
            log_info("Upload failed - file write failed");
            pushError(request, ESP_ERROR_FILE_WRITE, "File write failed");
        }
    }

    void WebUI_Server::uploadEnd(AsyncWebServerRequest* request, uintmax_t filesize) {
        auto state = uploadState(request);
        if (!state) {
            request->send(500, "text/plain", "Upload state unavailable\n");
            return;
        }

        if (flashBlocked()) {
            state->status         = UploadStatus::FAILED;
            state->rejectedMotion = true;
            log_info("Upload failed - motion active");
            return;  // Keep the file open for deferred cleanup.
        }

        if (!state->file) {
            state->status = UploadStatus::FAILED;
            log_info("Upload failed - file not open");
            pushError(request, ESP_ERROR_FILE_CLOSE, "File close failed");
            return;
        }

        FlashLease lease;
        if (!lease) {
            state->status         = UploadStatus::FAILED;
            state->rejectedMotion = true;
            log_info("Upload failed - motion active");
            return;
        }

        FluidPath   target   = state->target;
        FluidPath   part     = state->part;
        std::string pathname = target.string();

        // Ask whether the data actually landed.  write() fills a stdio buffer
        // and reports success for bytes that have not been written yet, so a
        // filesystem that fills up mid-upload is not visible until this flush.
        bool written_completely = state->file->close();
        delete state->file;
        state->file = nullptr;
        if (!written_completely) {
            if (!state->keepPart) {
                removeUploadPart(state);
            }
            state->status = UploadStatus::FAILED;
            log_info("Upload failed - could not write the whole file");
            pushError(request, ESP_ERROR_FILE_WRITE, "Upload failed, file not completely written");
            return;
        }

        log_debug("pathname " << pathname);

        // Check size.  The stream is closed but kept until here, so a mismatch
        // is discarded the same way as every other failure.
        if (filesize) {
            // file_size() throws std::filesystem_error, which an ErrorException
            // handler does not catch: use the error_code form.
            std::error_code size_ec;
            uintmax_t       actual_size = stdfs::file_size(part, size_ec);
            if (size_ec) {
                actual_size = 0;
            }

            if (filesize != actual_size) {
                if (!state->keepPart) {
                    removeUploadPart(state);
                }
                state->status = UploadStatus::FAILED;
                pushError(request, ESP_ERROR_UPLOAD, "File upload mismatch");
                log_info("Upload failed - size mismatch - exp " << filesize << " got " << actual_size);
                return;
            }
        }

        std::error_code ec;
        bool            existed  = stdfs::exists(target, ec);
        bool            keepPart = false;
        stdfs::rename(part, target, ec);
        if (ec && existed) {
            // FAT will not rename over an existing file.  Once the target is
            // removed, the part file is the only copy.
            std::error_code remove_ec;
            stdfs::remove(target, remove_ec);
            if (!remove_ec) {
                stdfs::rename(part, target, ec);
                keepPart = static_cast<bool>(ec);
            }
        }
        if (ec) {
            state->status   = UploadStatus::FAILED;
            state->keepPart = keepPart;
            log_debug("Cannot rename " << part << " to " << target << ": " << ec.message());
            pushError(request, ESP_ERROR_UPLOAD, "File rename failed");
            return;
        }

        HashFS::rehash_file(target);
        WebUICache::invalidate(pathname);
        state->status = UploadStatus::SUCCESSFUL;
    }

    void WebUI_Server::uploadCheck(AsyncWebServerRequest* request) {
        auto state = uploadState(request);
        if (!state) {
            return;
        }
        if (state->status == UploadStatus::FAILED && !state->rejectedMotion && !state->rejectedConflict && !state->rejectedUpload) {
            state->status = UploadStatus::CANCELLED;
            cancelUpload(request);
        }
    }

    void WebUI_Server::poll() {
        static uint32_t start_time = millis();
        pollUploadCleanup();
        if (_schedule_reboot and _schedule_reboot_time == millis()) {
            _schedule_reboot = false;
            protocol_send_event(&fullResetEvent);
        }
        if ((millis() - start_time) > 10000) {
            uint32_t heapsize = xPortGetFreeHeapSize();
            log_verbose("memory: " << heapsize << " min: " << heapLowWater);
            if (_socket_server) {
                _socket_server->cleanupClients(WEBUI_MAX_WS_CLIENTS);
                WSChannels::sendPing();
                // Clean up channels whose socket died without a DISCONNECT event.
                // Only silent-AND-disconnected channels are reaped, so the 60 s
                // window is just debounce against a slow initial handshake.
                WSChannels::reapStaleChannels(_socket_server, 60 * 1000);
            }
            start_time = millis();
        }
    }

    //check authentication
    AuthenticationLevel WebUI_Server::is_authenticated() {
        return AuthenticationLevel::LEVEL_ADMIN;
    }


    ModuleFactory::InstanceBuilder<WebUI_Server> __attribute__((init_priority(108))) webui_server_module("webuiserver", true);
}
