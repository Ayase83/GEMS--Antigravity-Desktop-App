#include "rba_player.h"
#include <cstring>

// =============================================================================
// rba_player.cpp — Fast on-demand lossless PBGRA32 RLE frame decoding
// =============================================================================

namespace gcm {

RbaStream::RbaStream() {}
RbaStream::~RbaStream() { Close(); }

bool RbaStream::Open(const std::wstring& path) {
    Close();
    _file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (_file == INVALID_HANDLE_VALUE) return false;

    // Read and validate "RBA1" header
    DWORD read = 0;
    if (!ReadFile(_file, &_hdr, sizeof(_hdr), &read, nullptr) || read != sizeof(_hdr)) {
        Close();
        return false;
    }
    if (_hdr.magic[0] != 'R' || _hdr.magic[1] != 'B' || _hdr.magic[2] != 'A' || _hdr.magic[3] != '1' ||
        _hdr.width == 0 || _hdr.height == 0 || _hdr.frameCount == 0 || _hdr.frameCount > 10000) {
        Close();
        return false;
    }

    // Load frame index table (300 * 16 bytes = 4.8 KB)
    _table.resize(_hdr.frameCount);
    DWORD tableBytes = (DWORD)(sizeof(RbaFrameEntry) * _hdr.frameCount);
    if (!ReadFile(_file, _table.data(), tableBytes, &read, nullptr) || read != tableBytes) {
        Close();
        return false;
    }
    return true;
}

void RbaStream::Close() {
    if (_file != INVALID_HANDLE_VALUE) {
        CloseHandle(_file);
        _file = INVALID_HANDLE_VALUE;
    }
    _hdr = {};
    _table.clear();
    _table.shrink_to_fit();
}

// Lossless 32-bit RLE decoder:
// The top 2 bits of each control byte encode the run type:
//   - 00xxxxxx          : short skip of (1..64) transparent pixels
//   - 01xxxxxx + 1 byte : long skip of (1..16384) transparent pixels
//   - 10xxxxxx + 4 bytes: repeat solid PBGRA pixel (1..64) times
//   - 11xxxxxx + N*4 B  : literal run of (1..64) distinct PBGRA pixels
bool RbaStream::DecodeFrame(uint32_t frameIndex, std::vector<uint32_t>& outPixels, std::vector<uint8_t>& scratch) {
    if (!IsOpen()) return false;
    frameIndex %= _hdr.frameCount;
    const RbaFrameEntry& ent = _table[frameIndex];

    // Clear target pixel buffer to transparent (144 * 128 * 4 = 73,728 bytes)
    size_t totalPx = (size_t)_hdr.width * (size_t)_hdr.height;
    if (outPixels.size() != totalPx) outPixels.resize(totalPx);
    std::memset(outPixels.data(), 0, totalPx * sizeof(uint32_t));

    if (ent.bw == 0 || ent.bh == 0 || ent.dataSize == 0) return true;

    // Read only this frame's compressed payload (~15 KB from the OS page cache)
    if (scratch.size() < ent.dataSize) scratch.resize(ent.dataSize);
    LARGE_INTEGER off;
    off.QuadPart = (LONGLONG)ent.dataOffset;
    if (!SetFilePointerEx(_file, off, nullptr, FILE_BEGIN)) return false;

    DWORD read = 0;
    if (!ReadFile(_file, scratch.data(), ent.dataSize, &read, nullptr) || read != ent.dataSize) {
        return false;
    }

    const uint8_t* p = scratch.data();
    const uint8_t* end = p + ent.dataSize;
    uint32_t bw = ent.bw;
    uint32_t bh = ent.bh;
    uint32_t bx = ent.bx;
    uint32_t by = ent.by;
    uint32_t fullW = _hdr.width;
    uint32_t totalBbox = bw * bh;
    uint32_t idx = 0;

    while (p < end && idx < totalBbox) {
        uint8_t ctrl = *p++;
        uint8_t mode = ctrl & 0xC0;
        if (mode == 0x00) {
            // Short transparent skip
            idx += (uint32_t)(ctrl & 0x3F) + 1;
        } else if (mode == 0x40) {
            // Long transparent skip
            if (p >= end) break;
            uint32_t lo = *p++;
            idx += ((((uint32_t)(ctrl & 0x3F)) << 8) | lo) + 1;
        } else if (mode == 0x80) {
            // Solid color repeat run (flat red/blue/black robot fills)
            uint32_t count = (uint32_t)(ctrl & 0x3F) + 1;
            if (p + 4 > end) break;
            uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            p += 4;
            for (uint32_t k = 0; k < count && idx < totalBbox; k++, idx++) {
                uint32_t lx = idx % bw;
                uint32_t ly = idx / bw;
                outPixels[(by + ly) * fullW + (bx + lx)] = px;
            }
        } else {
            // Literal run (anti-aliased outlines and glowing trails)
            uint32_t count = (uint32_t)(ctrl & 0x3F) + 1;
            if (p + count * 4 > end) break;
            for (uint32_t k = 0; k < count && idx < totalBbox; k++, idx++) {
                uint32_t px = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
                p += 4;
                uint32_t lx = idx % bw;
                uint32_t ly = idx / bw;
                outPixels[(by + ly) * fullW + (bx + lx)] = px;
            }
        }
    }
    return true;
}

std::wstring AvatarBank::GetRbaPath(AgentActivityState state) {
    const wchar_t* name = L"avatar_idle.rba";
    if (state == AgentActivityState::Working) name = L"avatar_working.rba";
    else if (state == AgentActivityState::Thinking) name = L"avatar_thinking.rba";
    else if (state == AgentActivityState::WaitingPermission) name = L"avatar_permission.rba";
    return GetExeDirectory() + L"\\assets\\" + name;
}

bool AvatarBank::EnsureStateOpen(AgentActivityState state) {
    int idx = (int)state;
    if (idx < 0 || idx >= 4) idx = 0;
    if (_streams[idx].IsOpen()) return true;
    return _streams[idx].Open(GetRbaPath(state));
}

RbaStream* AvatarBank::GetStream(AgentActivityState state) {
    int idx = (int)state;
    if (idx < 0 || idx >= 4) idx = 0;
    if (!_streams[idx].IsOpen()) {
        _streams[idx].Open(GetRbaPath(state));
    }
    return _streams[idx].IsOpen() ? &_streams[idx] : nullptr;
}

void AvatarBank::CloseAll() {
    for (int i = 0; i < 4; i++) {
        _streams[i].Close();
    }
}

void AvatarBank::TrimProcessMemory() {
    SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

} // namespace gcm
