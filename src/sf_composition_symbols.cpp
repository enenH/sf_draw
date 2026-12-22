#include "sf_composition_patch.h"

#include <elf.h>
#include <xz.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

namespace sf_composition::detail {
namespace {
bool fits(uint64_t total, uint64_t offset, uint64_t size) {
    return offset <= total && size <= total - offset;
}

struct ElfImage {
    const unsigned char* data;
    size_t size;
    Elf64_Ehdr header{};

    bool valid() {
        if (size < sizeof(header) || size > kMaxSymbolImage)
            return false;
        std::memcpy(&header, data, sizeof(header));
        return !std::memcmp(header.e_ident, ELFMAG, SELFMAG) &&
                header.e_ident[EI_CLASS] == ELFCLASS64 &&
                header.e_ident[EI_DATA] == ELFDATA2LSB &&
                header.e_ident[EI_VERSION] == EV_CURRENT &&
                header.e_version == EV_CURRENT && header.e_machine == EM_AARCH64 &&
                (header.e_type == ET_DYN || header.e_type == ET_EXEC) &&
                header.e_shentsize == sizeof(Elf64_Shdr) &&
                header.e_shnum && header.e_shstrndx < header.e_shnum &&
                fits(size, header.e_shoff, uint64_t{header.e_shnum} * sizeof(Elf64_Shdr));
    }
    Elf64_Shdr section(size_t index) const {
        Elf64_Shdr out;
        std::memcpy(&out, data + header.e_shoff + index * sizeof(out), sizeof(out));
        return out;
    }
    bool stringEquals(const Elf64_Shdr& strings, uint32_t offset, const char* text) const {
        const size_t length = std::strlen(text) + 1;
        return strings.sh_type == SHT_STRTAB &&
                fits(size, strings.sh_offset, strings.sh_size) &&
                fits(strings.sh_size, offset, length) &&
                !std::memcmp(data + strings.sh_offset + offset, text, length);
    }
    int scan(SymbolLocation& found) const {
        for (size_t i = 0; i < header.e_shnum; ++i) {
            const auto table = section(i);
            if (table.sh_type != SHT_SYMTAB && table.sh_type != SHT_DYNSYM)
                continue;
            if (table.sh_entsize != sizeof(Elf64_Sym) ||
                table.sh_size % sizeof(Elf64_Sym) || table.sh_link >= header.e_shnum ||
                !fits(size, table.sh_offset, table.sh_size))
                return -ENOEXEC;
            const auto strings = section(table.sh_link);
            if (strings.sh_type != SHT_STRTAB || !fits(size, strings.sh_offset, strings.sh_size))
                return -ENOEXEC;
            for (uint64_t offset = 0; offset < table.sh_size; offset += sizeof(Elf64_Sym)) {
                Elf64_Sym symbol;
                std::memcpy(&symbol, data + table.sh_offset + offset, sizeof(symbol));
                if (!stringEquals(strings, symbol.st_name, kSingleHandSymbol))
                    continue;
                if (symbol.st_shndx == SHN_UNDEF)
                    continue;
                if (ELF64_ST_TYPE(symbol.st_info) != STT_FUNC ||
                    symbol.st_shndx >= header.e_shnum || !symbol.st_value ||
                    symbol.st_value % 4 || symbol.st_size < 4 || symbol.st_size > 65536)
                    return -ENOEXEC;
                const auto code = section(symbol.st_shndx);
                // MiniDebugInfo keeps executable sections as NOBITS. Its value
                // is validated against the real image's PT_LOAD before use.
                if (!(code.sh_flags & SHF_EXECINSTR) || symbol.st_value < code.sh_addr ||
                    !fits(code.sh_size, symbol.st_value - code.sh_addr, symbol.st_size))
                    return -ENOEXEC;
                if (found.value && (found.value != symbol.st_value || found.size != symbol.st_size))
                    return -EEXIST;
                found = {symbol.st_value, symbol.st_size};
            }
        }
        return 0;
    }
};

int decompress(const unsigned char* input, size_t size, std::vector<unsigned char>& output) {
    static const bool initialized = [] {
        xz_crc32_init();
        xz_crc64_init();
        return true;
    }();
    (void)initialized;
    std::unique_ptr<xz_dec, decltype(&xz_dec_end)> decoder(
            xz_dec_init(XZ_DYNALLOC, 16 * 1024 * 1024), xz_dec_end);
    if (!decoder)
        return -ENOMEM;
    output.resize(256 * 1024);
    xz_buf buffer{};
    buffer.in = input;
    buffer.in_size = size;
    for (;;) {
        buffer.out = output.data();
        buffer.out_size = output.size();
        const size_t beforeIn = buffer.in_pos, beforeOut = buffer.out_pos;
        const auto status = xz_dec_run(decoder.get(), &buffer);
        if (status == XZ_STREAM_END) {
            // Permit XZ stream padding, but not a second stream or garbage.
            if ((size - buffer.in_pos) % 4 ||
                !std::all_of(input + buffer.in_pos, input + size,
                             [](unsigned char ch) { return ch == 0; }))
                return -ENOEXEC;
            output.resize(buffer.out_pos);
            return 0;
        }
        if (status != XZ_OK)
            return status == XZ_MEM_ERROR ? -ENOMEM : -ENOEXEC;
        if (buffer.out_pos == output.size()) {
            if (output.size() == kMaxSymbolImage)
                return -EFBIG;
            output.resize(std::min(output.size() * 2, kMaxSymbolImage));
        } else if (buffer.in_pos == beforeIn && buffer.out_pos == beforeOut) {
            return -ENOEXEC;
        }
    }
}
} // namespace

int findSingleHandSymbol(const void* bytes, size_t size, SymbolLocation& out) noexcept {
    out = {};
    if (!bytes)
        return -EINVAL;
    try {
        ElfImage image{static_cast<const unsigned char*>(bytes), size};
        if (!image.valid())
            return -ENOEXEC;
        SymbolLocation found;
        if (const int error = image.scan(found))
            return error;
        const auto names = image.section(image.header.e_shstrndx);
        bool decoded = false;
        for (size_t i = 0; i < image.header.e_shnum; ++i) {
            const auto section = image.section(i);
            if (!image.stringEquals(names, section.sh_name, ".gnu_debugdata"))
                continue;
            if (decoded || section.sh_type != SHT_PROGBITS || !section.sh_size ||
                !fits(size, section.sh_offset, section.sh_size))
                return -ENOEXEC;
            decoded = true;
            std::vector<unsigned char> expanded;
            if (const int error = decompress(image.data + section.sh_offset,
                                             section.sh_size, expanded))
                return error;
            ElfImage mini{expanded.data(), expanded.size()};
            if (!mini.valid())
                return -ENOEXEC;
            if (const int error = mini.scan(found))
                return error;
        }
        out = found;
        return 0;
    } catch (const std::bad_alloc&) {
        return -ENOMEM;
    } catch (...) {
        return -ENOEXEC;
    }
}

int makeReturnPatch(const void* bytes, size_t size, bool addressPac, ReturnPatch& out) noexcept {
    out = {};
    if (!bytes || size < 4)
        return -ENOEXEC;
    const auto* data = static_cast<const unsigned char*>(bytes);
    const auto wordAt = [&](size_t offset) {
        uint32_t word;
        std::memcpy(&word, data + offset, sizeof(word));
        return word;
    };
    size_t offset = 0;
    uint32_t word = wordAt(offset);
    if (word == 0xd503245f || word == 0xd503249f || word == 0xd50324df) {
        offset += 4; // BTI C/J/JC remains a valid landing pad.
        if (size - offset < 4)
            return -ENOEXEC;
        word = wordAt(offset);
    }
    uint32_t replacement = 0xd65f03c0; // RET
    if (word == 0xd503233f || word == 0xd503237f) { // PACIASP / PACIBSP
        if (addressPac)
            replacement = word == 0xd503233f ? 0xd65f0bff : 0xd65f0fff; // RETAA / RETAB
        offset += 4;
        if (size - offset < 4)
            return -ENOEXEC;
        word = wordAt(offset);
    }
    out = {static_cast<uint32_t>(offset), word, replacement};
    return 0;
}
} // namespace sf_composition::detail
