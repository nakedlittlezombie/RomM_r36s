// Minimal ZIP reader (stored + deflate entries), enough to unpack a
// single-rom download from the RomM /api/roms/download endpoint.
#pragma once
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <functional>
#include <zlib.h>

namespace mini_zip {

struct Entry {
    std::string name;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint16_t method = 0;      // 0 stored, 8 deflate
    uint32_t local_header_off = 0;
};

inline uint16_t rd16(const uint8_t* p) { return p[0] | (p[1] << 8); }
inline uint32_t rd32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

// Reads the central directory of an open FILE*. Returns entries.
inline std::vector<Entry> read_central(FILE* f, long fsize) {
    std::vector<Entry> out;
    // find End Of Central Directory record (scan back up to 64KB)
    long scan = std::min<long>(fsize, 65557);
    std::vector<uint8_t> tail(scan);
    fseek(f, fsize - scan, SEEK_SET);
    if (fread(tail.data(), 1, scan, f) != (size_t)scan) return out;
    long eocd_off = -1;
    for (long i = scan - 22; i >= 0; i--) {
        if (rd32(&tail[i]) == 0x06054b50) { eocd_off = i; break; }
    }
    if (eocd_off < 0) return out;
    uint16_t nent = rd16(&tail[eocd_off + 10]);
    uint32_t cd_off = rd32(&tail[eocd_off + 16]);
    fseek(f, cd_off, SEEK_SET);
    for (uint16_t i = 0; i < nent; i++) {
        uint8_t hdr[46];
        if (fread(hdr, 1, 46, f) != 46) break;
        if (rd32(hdr) != 0x02014b50) break;
        Entry e;
        e.method = rd16(hdr + 10);
        e.comp_size = rd32(hdr + 20);
        e.uncomp_size = rd32(hdr + 24);
        uint16_t nlen = rd16(hdr + 28), elen = rd16(hdr + 30), clen = rd16(hdr + 32);
        e.local_header_off = rd32(hdr + 42);
        std::string nm(nlen, '\0');
        if (nlen) { nm.resize(nlen); fread(&nm[0], 1, nlen, f); }
        // strip zip64 extra handling not needed for our sizes; skip extra+comment
        fseek(f, elen + clen, SEEK_CUR);
        e.name = nm;
        out.push_back(std::move(e));
    }
    return out;
}

// Callback receives (relative path inside zip, data buffer, len).
// Returns false if an entry fails to inflate.
typedef std::function<bool(const std::string&, const uint8_t*, size_t)> EntrySink;

inline bool extract_all(FILE* f, const std::vector<Entry>& entries, EntrySink sink) {
    for (const auto& e : entries) {
        if (e.name.empty() || e.name.back() == '/') continue; // dirs
        fseek(f, e.local_header_off, SEEK_SET);
        uint8_t lh[30];
        if (fread(lh, 1, 30, f) != 30 || rd32(lh) != 0x04034b50) return false;
        uint16_t nlen = rd16(lh + 26), elen = rd16(lh + 28);
        fseek(f, nlen + elen, SEEK_CUR);
        uint64_t comp = e.comp_size ? e.comp_size : 0;
        std::vector<uint8_t> in;
        if (e.method == 0) {
            in.resize((size_t)e.uncomp_size);
            if (e.uncomp_size && fread(in.data(), 1, (size_t)e.uncomp_size, f) != (size_t)e.uncomp_size) return false;
        } else if (e.method == 8) {
            in.resize((size_t)comp);
            if (comp && fread(in.data(), 1, (size_t)comp, f) != (size_t)comp) return false;
            // inflate
            std::vector<uint8_t> outbuf;
            outbuf.reserve((size_t)e.uncomp_size + 1);
            z_stream zs{};
            if (inflateInit(&zs) != Z_OK) return false;
            zs.next_in = in.data(); zs.avail_in = (uInt)in.size();
            uint8_t chunk[65536];
            int ret;
            do {
                zs.next_out = chunk; zs.avail_out = sizeof(chunk);
                ret = inflate(&zs, Z_NO_FLUSH);
                if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) { inflateEnd(&zs); return false; }
                outbuf.insert(outbuf.end(), chunk, chunk + (sizeof(chunk) - zs.avail_out));
            } while (ret != Z_STREAM_END && zs.avail_in > 0);
            inflateEnd(&zs);
            in.swap(outbuf);
        } else {
            return false; // unsupported method
        }
        if (!sink(e.name, in.data(), in.size())) return false;
    }
    return true;
}

} // namespace mini_zip
