// Copyright (c) 2026 - FluidNC contributors
// Use of this source code is governed by a GPLv3 license that can be found in the LICENSE file.

// PSRAM staging for file jobs.
//
// At boot, after the rest of the system has initialized, the pool measures
// the free PSRAM heap and reserves as many fixed-size chunks as fit while
// leaving a small runtime headroom.  A job is staged completely into chunks
// before it is nested, so job execution performs no filesystem I/O.

#pragma once

#include "Channel.h"
#include "Error.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

class InputFile;
class PsramStreamState;

enum class FeederPhase : uint8_t {
    None = 0,
    Waiting,
    Filling,
    Done,
    Faulted,
    Cancelled,
    Draining,
    Exited,
    StoragePaused,
    Verifying,
    StorageReady,
};

enum class StoragePauseState : uint8_t {
    None = 0,
    Paused,
    Verifying,
    Ready,
    Mismatch,
};

const char* psramFeederPhaseName(FeederPhase phase);
const char* psramStorageStateName(StoragePauseState state);

class PsramJobPool {
public:
    static constexpr size_t CHUNK_SIZE     = 64 * 1024;
    static constexpr size_t HEADROOM_BYTES = 2 * 1024 * 1024;

    struct Stats {
        bool     initialized        = false;
        size_t   psram_total        = 0;
        size_t   psram_free_boot    = 0;
        size_t   psram_largest_boot = 0;
        size_t   target_bytes       = 0;
        size_t   reserved_chunks    = 0;
        size_t   reserved_bytes     = 0;
        size_t   max_job_bytes      = 0;
        size_t   free_chunks        = 0;
        size_t   free_bytes         = 0;
        size_t   active_chunks      = 0;
        size_t   active_bytes       = 0;
        uint32_t staged_jobs        = 0;
        uint32_t stage_failures     = 0;
        uint64_t staged_bytes       = 0;
        uint32_t streaming_jobs     = 0;
        uint32_t underruns          = 0;
        uint64_t streamed_bytes     = 0;
        bool     feeder_active      = false;
        FeederPhase feeder_phase    = FeederPhase::None;
        uint32_t feeder_starts      = 0;
        uint32_t feeder_exits       = 0;
        uint32_t feeder_done        = 0;
        uint32_t feeder_faulted     = 0;
        uint32_t feeder_cancelled   = 0;
        uint32_t busy_rejects       = 0;
        StoragePauseState storage_state = StoragePauseState::None;
        bool     storage_resume_ready = false;
        uint32_t storage_pauses       = 0;
        uint32_t storage_resumes      = 0;
        uint32_t storage_verifications = 0;
        uint32_t storage_verify_failures = 0;
    };

    // One-shot boot-time sizing and reservation.  Safe to call more than once.
    void init();

    Stats stats();

    size_t   availableBytes();
    size_t   stagingMaxChunks();
    uint8_t* acquireChunk();
    void     releaseChunk(uint8_t* chunk);
    void     releaseChunks(std::vector<uint8_t*>& chunks);

    void noteStageSuccess(size_t bytes);
    void noteStageFailure();
    void noteStreamStart();
    void noteStreamedBytes(size_t bytes);
    void noteUnderrun();

    bool        feederActive();
    FeederPhase feederPhase();
    void        noteFeederStart();
    void        noteFeederPhase(FeederPhase phase);
    void        noteFeederOutcome(FeederPhase outcome);
    void        noteFeederExit();
    void        noteBusyReject();
    void        noteStoragePause();
    void        noteStorageResume();
    void        noteStorageVerified();
    void        noteStorageVerifyFailure();
    void        noteStorageState(StoragePauseState state);
    void        noteStorageResumeReady(bool ready);


private:
    mutable std::mutex    _mutex;
    std::vector<uint8_t*> _freeChunks;
    bool                  _initialized        = false;
    size_t                _psramTotal         = 0;
    size_t                _psramFreeBoot      = 0;
    size_t                _psramLargestBoot   = 0;
    size_t                _targetBytes        = 0;
    size_t                _reservedChunks     = 0;
    size_t                _reservedBytes      = 0;
    uint32_t              _stagedJobs         = 0;
    uint32_t              _stageFailures      = 0;
    uint64_t              _stagedBytes        = 0;
    uint32_t              _streamingJobs      = 0;
    uint32_t              _underruns          = 0;
    uint64_t              _streamedBytes      = 0;
    bool                  _feederActive       = false;
    FeederPhase           _feederPhase        = FeederPhase::None;
    uint32_t              _feederStarts       = 0;
    uint32_t              _feederExits        = 0;
    uint32_t              _feederDone         = 0;
    uint32_t              _feederFaulted      = 0;
    uint32_t              _feederCancelled    = 0;
    uint32_t              _busyRejects        = 0;
    uint32_t              _storagePauses      = 0;
    uint32_t              _storageResumes     = 0;
    uint32_t              _storageVerifications = 0;
    uint32_t              _storageVerifyFailures = 0;
    StoragePauseState     _storageState       = StoragePauseState::None;
    bool                  _storageResumeReady = false;
};

extern PsramJobPool psramJobPool;

class PsramJobBuffer {
    std::vector<uint8_t*> _chunks;
    size_t                _size = 0;

    void release();

public:
    PsramJobBuffer() = default;
    PsramJobBuffer(const PsramJobBuffer&)            = delete;
    PsramJobBuffer& operator=(const PsramJobBuffer&) = delete;
    PsramJobBuffer(PsramJobBuffer&& other) noexcept;
    PsramJobBuffer& operator=(PsramJobBuffer&& other) noexcept;
    ~PsramJobBuffer();

    bool           reserveChunks(size_t count);
    bool           acquireChunk();
    void           dropLastChunk();
    uint8_t*       lastChunk();
    uint8_t*       chunkForWrite(size_t index);
    const uint8_t* chunk(size_t index) const;
    size_t         chunkCount() const { return _chunks.size(); }
    size_t         size() const { return _size; }
    void           setSize(size_t size) { _size = size; }
};

// Memory-backed job channel with the same line/error/progress behavior as
// InputFile, reading only from a staged PSRAM snapshot.
class PsramInputFile : public Channel {
private:
    PsramJobBuffer _buffer;
    std::string    _path;
    Error          _pending_error = Error::Ok;
    size_t         _blank_lines   = 0;
    size_t         _pos           = 0;
    size_t         _chunkIndex    = 0;
    size_t         _chunkOffset   = 0;
    const uint8_t* _chunkPtr      = nullptr;

    void end_message();
    int  nextByte();

public:
    PsramInputFile(PsramJobBuffer&& buffer, const std::string& path);

    PsramInputFile(const PsramInputFile&)            = delete;
    PsramInputFile& operator=(const PsramInputFile&) = delete;

    Error readLine(char* line, size_t maxlen);

    size_t write(uint8_t) override { return 0; }
    size_t write(const uint8_t*, size_t) override { return 0; }
    void   ack(Error status) override;
    Error  pollLine(char* line) override;

    size_t      position() override { return _pos; }
    void        set_position(size_t pos) override;
    size_t      size() const { return _buffer.size(); }
    std::string path() const { return _path; }

    ~PsramInputFile() override;
};

// Streaming job channel for files larger than the PSRAM pool.  The feeder
// task reads the file into recycled chunks; the channel consumes chunks and
// never waits for USB or filesystem I/O.
class PsramStreamInputFile : public Channel {
private:
    std::shared_ptr<PsramStreamState> _stream;
    std::string                       _path;
    Error                             _pending_error = Error::Ok;
    size_t                            _blank_lines   = 0;
    size_t                            _pos           = 0;
    char                              _partial[Channel::maxLine] = {};
    size_t                            _partialLen       = 0;
    bool                              _partialTooLong   = false;
    const uint8_t*                    _chunkPtr         = nullptr;
    uint32_t                          _chunkOffset      = 0;
    uint32_t                          _chunkLen         = 0;
    int                               _noByteStatus     = 0;  // 0 ok, 1 no data, 2 done, 3 error
    uint32_t                          _starvedSince     = 0;
    bool                              _starved          = false;
    bool                              _failed           = false;

    void end_message();
    int  nextByte();
    void clearPartial();

public:
    PsramStreamInputFile(std::shared_ptr<PsramStreamState> stream, const std::string& path);

    PsramStreamInputFile(const PsramStreamInputFile&)            = delete;
    PsramStreamInputFile& operator=(const PsramStreamInputFile&) = delete;

    Error readLine(char* line, size_t maxlen);

    size_t write(uint8_t) override { return 0; }
    size_t write(const uint8_t*, size_t) override { return 0; }
    void   ack(Error status) override;
    Error  pollLine(char* line) override;

    size_t      position() override { return _pos; }
    void        set_position(size_t pos) override;
    size_t      size() const;
    std::string path() const { return _path; }

    ~PsramStreamInputFile() override;
};

// Read the source file into PSRAM.  Files that fit are returned as an
// immutable PsramInputFile snapshot.  Larger files prefill the pool and hand
// the source to the streaming feeder task.  On a streaming success, source is
// set to nullptr because ownership moved into the stream state.
//
// waitForPsramFeederReady() waits a bounded time for a previous streaming
// feeder task to exit before a new file job opens its source or touches the
// pool.  If the old feeder is still blocked/draining, it logs state/free info
// and returns Error::FsStreamDraining (87) so the caller can retry later.
Error waitForPsramFeederReady(Channel& out);
Error stagePsramJob(InputFile*& source, Channel& out, Channel*& result);

// Streaming USB storage-loss pause/resume support.
bool psramJobStoragePaused();
bool psramJobResumeReady();
void psramJobResumeFromStoragePause();
void psramJobPollStorage();
