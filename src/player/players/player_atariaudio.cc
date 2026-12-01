// SPDX-License-Identifier: LGPL-2.1-or-later AND CC-PDM-1.0
// SPDX-AI-Disclosure: ai-assisted
// Copyright (C) 2026 Matti Tiainen <mvtiaine@cc.hut.fi>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "common/logger.h"
#include "common/strings.h"
#include "player/player.h"

#include "3rdparty/replay/atariaudio/AtariAudio.h"
#include "3rdparty/replay/atariaudio/external/ice_24.h"
#include "3rdparty/replay/atariaudio/external/lzh.h"

using namespace std;
using namespace common;
using namespace player;

namespace {

constexpr size_t mixBufSize(const int frequency) noexcept {
    return 4 * (frequency / 50 + (frequency % 50 != 0 ? 1 : 0));
}

// is_our_file may receive only a truncated prefix of large files; don't depack beyond this
constexpr size_t MAX_PACKED_FILE_SIZE = 256 * 1024;
// sanity cap on a packer header's claimed decompressed size (real files decompress to <1MB)
constexpr size_t MAX_DECOMPRESSED_SIZE = 8 * 1024 * 1024;

bool is_sndh_magic(const char *p) noexcept {
    return p[0] == 0x60 && memcmp(p + 12, "SNDH", 4) == 0;
}

bool is_ym_magic(const char *p) noexcept {
    return memcmp(p, "YM2!", 4) == 0 || memcmp(p, "YM3!", 4) == 0 || memcmp(p, "YM3b", 4) == 0;
}

// ICE! depacks backwards, so the start of the depacked SNDH (including its "SNDH" magic at
// depacked offset 12) is often emitted as near-literal bytes just after the 12-byte ICE! header.
// Fast path: scan a small window for the literal. But interleaved control bytes can split the
// magic, so fall back to depacking and checking the real SNDH header. To avoid false positives
// on arbitrary ICE! archives, the fallback only runs for .sndh / sndh.* filenames.
bool is_sndh_filename(const char *path) noexcept {
    if (!path) return false;
    string base = split(path, "/").back();
    transform(base.begin(), base.end(), base.begin(), ::tolower);
    return ends_with(base, ".sndh") || starts_with(base, "sndh.");
}

bool is_ice_packed_sndh(const char *path, const char *buf, size_t bufsize, size_t /*filesize*/) noexcept {
    constexpr size_t header = 12; // "ICE!" + packed size + original size
    constexpr size_t window = 32; // observed "SNDH" at offset 0x14-0x16
    if (bufsize > header + 4) {
        const size_t last = bufsize - 4 < header + window ? bufsize - 4 : header + window;
        for (size_t i = header; i <= last; i++) {
            if (memcmp(buf + i, "SNDH", 4) == 0) return true;
        }
    }
    // fast path missed (control bytes can split the magic); only .sndh files are candidates
    if (!is_sndh_filename(path)) return false;
    auto *src = const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(buf));
    const long packedsize = ice_24_packedsize(src);
    const long origsize = ice_24_origsize(src);
    // ICE! depacks backwards from the end of the packed stream, so the SNDH header (depacked
    // offset 0) is produced last and is only recoverable when the whole packed payload is in the
    // buffer. If it is, depack and verify; if the buffer is truncated we cannot verify, so trust
    // the .sndh extension.
    if (packedsize > 0 && static_cast<size_t>(packedsize) <= bufsize
        && origsize > 16 && static_cast<size_t>(origsize) <= MAX_DECOMPRESSED_SIZE) {
        auto *out = static_cast<char *>(AtariAudioMalloc(static_cast<size_t>(origsize)));
        if (!out) return false;
        const long csize = ice_24_depack(src, reinterpret_cast<unsigned char *>(out));
        const bool ok = csize == origsize && is_sndh_magic(out);
        AtariAudioFree(out);
        return ok;
    }
    return true; // truncated: cannot verify, trust the .sndh extension
}

// LZH is real LZ compression so the magic is not visible in the packed stream; depack and
// verify the payload actually starts with a YM magic. The generic -lh5- header alone matches
// arbitrary LZH archives, so only attempt this for .ym / ym.* filenames. If the file is larger
// than the probe window it is truncated and cannot be verified, so trust the extension.
bool is_ym_filename(const char *path) noexcept {
    if (!path) return false;
    string base = split(path, "/").back();
    transform(base.begin(), base.end(), base.begin(), ::tolower);
    return ends_with(base, ".ym") || starts_with(base, "ym.");
}

bool is_lzh_packed_ym(const char *path, const char *buf, size_t bufsize, size_t filesize) noexcept {
    if (!is_ym_filename(path)) return false;
    if (!LzhDepacker::IsLzhPacked(buf, static_cast<uint32_t>(bufsize))) return false;
    // if the file is larger than the probe window it is truncated and cannot be depacked
    // reliably; trust the .ym extension instead
    if (filesize > MAX_PACKED_FILE_SIZE) return true;
    if (static_cast<uint32_t>(*reinterpret_cast<const le_uint32_t *>(buf + 11)) > MAX_DECOMPRESSED_SIZE) return false; // sanity cap on decompressed size
    LzhDepacker lzh;
    uint32_t outsize = 0;
    void *out = lzh.Unpack(buf, static_cast<uint32_t>(bufsize), outsize);
    if (!out) return false;
    const auto *p = static_cast<const char *>(out);
    const bool ok = outsize > 16 && (is_ym_magic(p) || memcmp(p + 4, "LeOnArD!", 8) == 0);
    AtariAudioFree(out);
    return ok;
}

// mirrors AtariAudioRenderer::QuickFileTypeCheck (protected in the vendor class), but only
// accepts ICE!/LZH containers whose payload is actually a SNDH/YM file, not arbitrary packed data.
bool probe_atari(const char *path, const char *buf, size_t bufsize, size_t filesize) noexcept {
    if (bufsize <= 16) return false;
    if (is_sndh_magic(buf)) return true;
    if (memcmp(buf + 4, "LeOnArD!", 8) == 0) return true;
    if (is_ym_magic(buf)) return true;
    if (ice_24_header(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(buf)))) {
        return is_ice_packed_sndh(path, buf, bufsize, filesize);
    }
    return is_lzh_packed_ym(path, buf, bufsize, filesize);
}

// SNDH: 3 YM voices + STE DAC; YM digimix is a single sample stream
int count_channels(const AtariAudioRenderer::SongInfo &si) noexcept {
    if (si.fileType == AtariAudioRenderer::eFileType::eSndh) return 4;
    return strcmp(si.fileFormat, "YM Digimix") == 0 ? 1 : 3;
}

struct atariaudio_context {
    AtariAudioRenderer *renderer = nullptr;
    size_t duration_bytes = 0; // full stereo render length; 0 = unknown
    // mono render scratch, duplicated to interleaved stereo in render()
    vector<int16_t> monobuf;

    ~atariaudio_context() {
        if (renderer) AtariAudioRenderer::Destroy(renderer);
    }
};

} // namespace {}

namespace player::atariaudio {

void init() noexcept {}

void shutdown() noexcept {}

bool is_our_file(const char *path, const char *buf, size_t bufsize, size_t filesize) noexcept {
    return probe_atari(path, buf, bufsize, filesize);
}

optional<ModuleInfo> parse(const char *path, const char *buf, size_t size) noexcept {
    auto *ar = AtariAudioRenderer::Create(buf, static_cast<uint32_t>(size), PRECALC_FREQ);
    if (!ar) {
        DEBUG("player_atariaudio::parse open failed for %s\n", path);
        return {};
    }
    const auto &si = ar->GetSongInfo();
    const auto info = ModuleInfo{Player::atariaudio, si.fileFormat, path,
                                 1, si.subsongCount, si.defaultSubsong, count_channels(si)};
    AtariAudioRenderer::Destroy(ar);
    return info;
}

optional<PlayerState> play(const char *path, const char *buf, size_t size, int subsong, const PlayerConfig &config) noexcept {
    assert(config.player == Player::atariaudio || config.player == Player::NONE);
    assert(config.tag == Player::atariaudio || config.tag == Player::NONE);
    assert(subsong >= 1);
    auto *context = new (nothrow) atariaudio_context;
    assert(context);
    context->renderer = AtariAudioRenderer::Create(buf, static_cast<uint32_t>(size), config.frequency);
    if (!context->renderer) {
        ERR("player_atariaudio::play open failed for %s\n", path);
        delete context;
        return {};
    }
    if (!context->renderer->InitSubSong(subsong)) {
        ERR("player_atariaudio::play could not init subsong %d of %s\n", subsong, path);
        delete context;
        return {};
    }
    // songs loop by default; the duration tells when to stop (0 = unknown)
    context->duration_bytes = static_cast<size_t>(context->renderer->GetSubsongDurationSample(subsong)) * 4;
    context->monobuf.resize(mixBufSize(config.frequency) / 4);
    // engine renders mono int16, duplicated to stereo in render(); stereo=false tells the
    // songend detector the channels are identical so it can skip the L+R downmix
    return PlayerState {Player::atariaudio, subsong, config.frequency, config.endian != endian::native,
                        context, false, mixBufSize(config.frequency), 0, 0};
}

pair<SongEnd::Status, size_t> render(PlayerState &state, char *buf, size_t size) noexcept {
    assert(state.player == Player::atariaudio);
    assert(size >= state.buffer_size);
    const auto context = static_cast<atariaudio_context*>(state.context);
    assert(context);
    const auto frames = static_cast<uint32_t>(state.buffer_size / 4);
    assert(frames <= context->monobuf.size());
    context->renderer->AudioRender(context->monobuf.data(), frames);
    auto *dst = reinterpret_cast<int16_t *>(buf);
    for (uint32_t i = 0; i < frames; i++) {
        const int16_t s = context->monobuf[i];
        dst[2 * i] = s;
        dst[2 * i + 1] = s;
    }
    const bool songend = context->duration_bytes > 0 &&
        state.total_bytes + state.buffer_size >= context->duration_bytes;
    return pair<SongEnd::Status, size_t>(songend ? SongEnd::PLAYER : SongEnd::NONE, state.buffer_size);
}

bool stop(PlayerState &state) noexcept {
    assert(state.player == Player::atariaudio);
    if (state.context) {
        const auto context = static_cast<atariaudio_context*>(state.context);
        assert(context);
        delete context;
    }
    return true;
}

bool restart(PlayerState &state) noexcept {
    assert(state.player == Player::atariaudio);
    const auto context = static_cast<atariaudio_context*>(state.context);
    assert(context);
    return context->renderer->InitSubSong(state.subsong);
}

} // namespace player::atariaudio
