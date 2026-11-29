#ifndef PROJECTV_ZIP_ARCHIVE_HPP
#define PROJECTV_ZIP_ARCHIVE_HPP

// A read-only zip reader, just enough for Minecraft's client jar and resource packs.
//
// Both are plain zip files, and what the voxelizer wants out of them is a few thousand small JSON
// and PNG entries by name. So this reads the central directory once (the index at the end of the
// file), keeps a name -> entry map, and inflates an entry on request. Stored and deflated entries
// are handled, which is everything a jar or a pack uses; zip64, encryption and spanning are not.
// zlib is already linked for the region files.

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <zlib.h>

namespace zip {

class Archive {
public:
    /**
     * Reads the archive's central directory.
     * @param path The .zip or .jar file.
     * @return bool True if the directory was found and parsed.
     */
    bool open(const std::filesystem::path& path) {
        std::ifstream stream(path, std::ios::binary);
        if (!stream) return false;
        data_.assign(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>());
        if (data_.size() < 22) return false;

        // The end-of-central-directory record sits in the last 22 bytes plus up to 64 KiB of comment.
        size_t searchStart = data_.size() > 22 + 65535 ? data_.size() - 22 - 65535 : 0;
        size_t record = SIZE_MAX;
        for (size_t at = data_.size() - 22 + 1; at-- > searchStart;) {
            if (read32(at) == 0x06054b50u) { record = at; break; }
        }
        if (record == SIZE_MAX) return false;

        uint16_t entryCount = read16(record + 10);
        size_t offset = read32(record + 16);
        for (uint16_t i = 0; i < entryCount; i++) {
            if (offset + 46 > data_.size() || read32(offset) != 0x02014b50u) return false;
            Entry entry;
            entry.method = read16(offset + 10);
            entry.compressedSize = read32(offset + 20);
            entry.size = read32(offset + 24);
            uint16_t nameLength = read16(offset + 28);
            uint16_t extraLength = read16(offset + 30);
            uint16_t commentLength = read16(offset + 32);
            entry.localHeader = read32(offset + 42);
            if (offset + 46 + nameLength > data_.size()) return false;
            std::string name(reinterpret_cast<const char*>(data_.data() + offset + 46), nameLength);
            entries_.emplace(std::move(name), entry);
            offset += 46 + size_t(nameLength) + extraLength + commentLength;
        }
        return true;
    }

    bool contains(const std::string& name) const { return entries_.count(name) != 0; }

    /**
     * Extracts one entry.
     * @param name The entry's path inside the archive ("assets/minecraft/blockstates/torch.json").
     * @param out Receives the entry's bytes.
     * @return bool False if the entry is missing, uses an unsupported method, or is corrupt.
     */
    bool read(const std::string& name, std::vector<uint8_t>& out) const {
        auto found = entries_.find(name);
        if (found == entries_.end()) return false;
        const Entry& entry = found->second;

        size_t header = entry.localHeader;
        if (header + 30 > data_.size() || read32(header) != 0x04034b50u) return false;
        size_t start = header + 30 + read16(header + 26) + read16(header + 28);
        if (start + entry.compressedSize > data_.size()) return false;
        const uint8_t* payload = data_.data() + start;

        if (entry.method == 0) {
            out.assign(payload, payload + entry.compressedSize);
            return true;
        }
        if (entry.method != 8) return false;

        out.resize(entry.size);
        z_stream stream{};
        if (inflateInit2(&stream, -MAX_WBITS) != Z_OK) return false; // raw deflate, no zlib header
        stream.next_in = const_cast<Bytef*>(payload);
        stream.avail_in = uInt(entry.compressedSize);
        stream.next_out = out.data();
        stream.avail_out = uInt(out.size());
        int status = inflate(&stream, Z_FINISH);
        inflateEnd(&stream);
        return status == Z_STREAM_END;
    }

private:
    struct Entry {
        uint16_t method = 0;
        uint32_t compressedSize = 0, size = 0, localHeader = 0;
    };

    uint16_t read16(size_t at) const { return uint16_t(data_[at] | (data_[at + 1] << 8)); }
    uint32_t read32(size_t at) const {
        return uint32_t(data_[at]) | (uint32_t(data_[at + 1]) << 8) | (uint32_t(data_[at + 2]) << 16) |
               (uint32_t(data_[at + 3]) << 24);
    }

    std::vector<uint8_t> data_;
    std::unordered_map<std::string, Entry> entries_;
};

} // namespace zip

#endif // PROJECTV_ZIP_ARCHIVE_HPP
