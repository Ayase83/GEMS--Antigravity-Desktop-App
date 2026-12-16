#pragma once
#include "models.h"
#include <cstdint>
#include <string>
#include <vector>

// =============================================================================
// rba_player.h — Streaming decoder for compact ".rba" 30-fps animations
// =============================================================================
// Custom ".rba" (Robot Binary Animation) format designed for ultra-low RAM:
//   - Instead of holding a 22 MB uncompressed RGBA sprite sheet per state in RAM,
//     each 144x128 frame is stored individually using lossless 32-bit premultiplied
//     BGRA Run-Length Encoding (~15 KB/frame).
//   - Only the tiny 4.8 KB index table (300 frames) stays resident in RAM, and
//     only the single currently displayed frame (72 KB) is decoded on demand (~30 us).
//   - This keeps Gems' private memory footprint around ~3.3 MB at 30 fps.
// =============================================================================

namespace gcm {

// 24-byte header at the start of every .rba file
struct RbaHeader {
    char magic[4];       // File signature "RBA1"
    uint32_t width;      // Frame width in pixels (144)
    uint32_t height;     // Frame height in pixels (128)
    uint32_t frameCount; // Total frames in loop (300)
    uint32_t fps;        // Target playback framerate (30 fps)
    uint32_t reserved;   // Reserved (0)
};

// 16-byte index entry describing the file offset and tight non-transparent bounding box of a frame
struct RbaFrameEntry {
    uint32_t dataOffset; // Byte offset of RLE payload in file
    uint32_t dataSize;   // Compressed payload size in bytes
    uint16_t bx;         // Bounding box X origin
    uint16_t by;         // Bounding box Y origin
    uint16_t bw;         // Bounding box width
    uint16_t bh;         // Bounding box height
};

// Streaming reader for a single .rba animation file
class RbaStream {
public:
    RbaStream();
    ~RbaStream();

    // Opens the .rba file and loads only its 4.8 KB frame index table
    bool Open(const std::wstring& path);

    // Closes the file handle and releases the index table
    void Close();

    bool IsOpen() const { return _file != INVALID_HANDLE_VALUE && _hdr.frameCount > 0; }
    uint32_t Width() const { return _hdr.width; }
    uint32_t Height() const { return _hdr.height; }
    uint32_t FrameCount() const { return _hdr.frameCount; }
    uint32_t Fps() const { return _hdr.fps; }

    // Decodes the requested frame on the fly into the caller-owned PBGRA32 buffer (reused across frames)
    bool DecodeFrame(uint32_t frameIndex, std::vector<uint32_t>& outPixels, std::vector<uint8_t>& scratch);

private:
    HANDLE _file = INVALID_HANDLE_VALUE;
    RbaHeader _hdr = {};
    std::vector<RbaFrameEntry> _table;
};

// Manages the 4 robot animation streams (Idle, Thinking, Working, WaitingPermission)
class AvatarBank {
public:
    bool EnsureStateOpen(AgentActivityState state);
    RbaStream* GetStream(AgentActivityState state);

    // Closes all open file handles (used when entering standby)
    void CloseAll();

    // Asks Windows to trim the process working set immediately
    static void TrimProcessMemory();

    // Returns the full path to the .rba file for a given activity state
    static std::wstring GetRbaPath(AgentActivityState state);

private:
    RbaStream _streams[4];
};

} // namespace gcm
