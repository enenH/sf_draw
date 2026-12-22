#include "sf_composition.h"
#include "sf_composition_patch.h"

#include <android/log.h>
#include <asm/hwcap.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <linux/membarrier.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits.h>

namespace sf_composition::detail {
namespace {
constexpr int kProtBti = 0x10;
constexpr int kProtMte = 0x20;

bool fits(uint64_t total, uint64_t offset, uint64_t count) {
    return offset <= total && count <= total - offset;
}

struct Mapping {
    void* bytes = MAP_FAILED;
    size_t size = 0;
    ~Mapping() { if (bytes != MAP_FAILED) munmap(bytes, size); }
};

struct HostImage {
    uintptr_t bias = 0;
    const Elf64_Phdr* headers = nullptr;
    size_t count = 0;
    std::array<char, PATH_MAX> path{};
};

struct Images {
    std::array<HostImage, 4> images{};
    size_t count = 0;
    bool overflow = false;
    std::array<char, PATH_MAX> executable{};
};

int collectImages(dl_phdr_info* info, size_t, void* opaque) {
    auto& out = *static_cast<Images*>(opaque);
    const char* path = info->dlpi_name && *info->dlpi_name
            ? info->dlpi_name : out.executable.data();
    if (std::strncmp(path, "/system/", 8) && std::strncmp(path, "/apex/", 6) &&
        std::strncmp(path, "/system_ext/", 12))
        return 0;
    const char* slash = std::strrchr(path, '/');
    if (!slash || (std::strcmp(slash + 1, "surfaceflinger") &&
                   std::strcmp(slash + 1, "libsurfaceflinger.so")))
        return 0;
    if (out.count == out.images.size() || std::strlen(path) >= PATH_MAX) {
        out.overflow = true;
        return 1;
    }
    auto& image = out.images[out.count++];
    image.bias = info->dlpi_addr;
    image.headers = info->dlpi_phdr;
    image.count = info->dlpi_phnum;
    std::strcpy(image.path.data(), path);
    return 0;
}

bool loadedRange(const HostImage& image, uint64_t value, uint64_t size, uint32_t flags) {
    if (value > UINTPTR_MAX - image.bias || size > UINTPTR_MAX - image.bias - value)
        return false;
    for (size_t i = 0; i < image.count; ++i) {
        const auto& ph = image.headers[i];
        if (ph.p_type == PT_LOAD && (ph.p_flags & flags) == flags && value >= ph.p_vaddr &&
            fits(ph.p_memsz, value - ph.p_vaddr, size))
            return true;
    }
    return false;
}

bool matchingIdentity(const HostImage& image, const unsigned char* file, size_t size) {
    Elf64_Ehdr header;
    if (size < sizeof(header))
        return false;
    std::memcpy(&header, file, sizeof(header));
    if (header.e_phentsize != sizeof(Elf64_Phdr) || header.e_phnum != image.count ||
        !fits(size, header.e_phoff, image.count * sizeof(Elf64_Phdr)))
        return false;
    bool buildId = false;
    for (size_t i = 0; i < image.count; ++i) {
        Elf64_Phdr ph;
        std::memcpy(&ph, file + header.e_phoff + i * sizeof(ph), sizeof(ph));
        if (std::memcmp(&ph, image.headers + i, sizeof(ph)))
            return false;
        if (ph.p_type != PT_NOTE)
            continue;
        if (ph.p_filesz > 65536 || !fits(size, ph.p_offset, ph.p_filesz) ||
            !loadedRange(image, ph.p_vaddr, ph.p_filesz, PF_R))
            return false;
        for (uint64_t offset = 0; fits(ph.p_filesz, offset, sizeof(Elf64_Nhdr));) {
            Elf64_Nhdr note;
            std::memcpy(&note, file + ph.p_offset + offset, sizeof(note));
            const uint64_t nameSize = (uint64_t{note.n_namesz} + 3) & ~uint64_t{3};
            const uint64_t descSize = (uint64_t{note.n_descsz} + 3) & ~uint64_t{3};
            const uint64_t total = sizeof(note) + nameSize + descSize;
            if (!fits(ph.p_filesz, offset, total))
                return false;
            if (note.n_type == NT_GNU_BUILD_ID && note.n_namesz == 4 &&
                !std::memcmp(file + ph.p_offset + offset + sizeof(note), "GNU", 4)) {
                if (!note.n_descsz || note.n_descsz > 64 ||
                    std::memcmp(file + ph.p_offset + offset,
                                reinterpret_cast<const void*>(image.bias + ph.p_vaddr + offset), total))
                    return false;
                buildId = true;
            }
            offset += total;
        }
    }
    return buildId;
}

Result locate(uintptr_t& address, ReturnPatch& plan) {
    Images images;
    const ssize_t length = readlink("/proc/self/exe", images.executable.data(), PATH_MAX - 1);
    if (length <= 0 || length >= PATH_MAX - 1)
        return {"patch-host-executable", -ENOENT};
    images.executable[length] = '\0';
    dl_iterate_phdr(collectImages, &images);
    if (images.overflow)
        return {"patch-host-images", -E2BIG};
    for (size_t i = 0; i < images.count; ++i) {
        const auto& host = images.images[i];
        const int fd = open(host.path.data(), O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return {"patch-open-host", -errno};
        struct stat status{};
        const bool valid = fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
                status.st_size >= static_cast<off_t>(sizeof(Elf64_Ehdr)) &&
                status.st_size <= static_cast<off_t>(kMaxSymbolImage);
        Mapping file;
        if (valid) {
            file.size = status.st_size;
            file.bytes = mmap(nullptr, file.size, PROT_READ, MAP_PRIVATE, fd, 0);
        }
        const int mapError = errno;
        close(fd);
        if (!valid || file.bytes == MAP_FAILED)
            return {"patch-map-host", valid ? -mapError : -ENOEXEC};
        SymbolLocation symbol;
        if (const int error = findSingleHandSymbol(file.bytes, file.size, symbol))
            return {"patch-symbol-table", error};
        if (!symbol.value)
            continue;
        if (address)
            return {"patch-ambiguous-signature", -EEXIST};
        const auto* bytes = static_cast<const unsigned char*>(file.bytes);
        if (!matchingIdentity(host, bytes, file.size) ||
            !loadedRange(host, symbol.value, symbol.size, PF_R | PF_X))
            return {"patch-host-identity", -ESTALE};
        const unsigned char* original = nullptr;
        for (size_t p = 0; p < host.count; ++p) {
            const auto& ph = host.headers[p];
            if (ph.p_type == PT_LOAD && (ph.p_flags & (PF_R | PF_X)) == (PF_R | PF_X) &&
                symbol.value >= ph.p_vaddr &&
                fits(ph.p_filesz, symbol.value - ph.p_vaddr, symbol.size) &&
                fits(file.size, ph.p_offset, ph.p_filesz)) {
                original = bytes + ph.p_offset + symbol.value - ph.p_vaddr;
                break;
            }
        }
        if (!original)
            return {"patch-symbol-range", -ENOEXEC};
        const uintptr_t entry = host.bias + symbol.value;
        if (std::memcmp(reinterpret_cast<const void*>(entry), original, symbol.size))
            return {"patch-host-code-changed", -ESTALE};
        if (const int error = makeReturnPatch(original, symbol.size,
                                             (getauxval(AT_HWCAP) & HWCAP_PACA) != 0, plan))
            return {"patch-return-layout", error};
        address = entry + plan.offset;
    }
    return {};
}

// The data-store/readback alone does not synchronize another CPU's instruction
// stream. Require kernel sync-core support, including on restoration.
int prepareSync() {
    static const int result = [] {
        const long available = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
        if (available < 0)
            return -errno;
        if (!(available & MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE) ||
            !(available & MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE))
            return -ENOTSUP;
        if (syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0))
            return -errno;
        return 0;
    }();
    return result;
}

int syncCode(uintptr_t address) {
    __builtin___clear_cache(reinterpret_cast<char*>(address), reinterpret_cast<char*>(address + 4));
    return syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE, 0, 0) == 0
            ? 0 : -errno;
}

int mappingProtection(uintptr_t page, size_t pageSize) {
    FILE* maps = std::fopen("/proc/self/smaps", "re");
    if (!maps)
        return -errno;
    char line[1024];
    bool selected = false;
    int protection = -ENOENT;
    bool flagsFound = false;
    while (std::fgets(line, sizeof(line), maps)) {
        unsigned long begin, end;
        char permissions[5]{};
        if (std::sscanf(line, "%lx-%lx %4s", &begin, &end, permissions) == 3) {
            if (selected)
                break;
            selected = page >= begin && page < end && pageSize <= end - page;
            if (selected) {
                if (permissions[0] != 'r' || permissions[1] != '-' ||
                    permissions[2] != 'x' || permissions[3] != 'p') {
                    protection = -EPERM;
                    break;
                }
                protection = PROT_READ | PROT_EXEC;
            }
        } else if (selected && !std::strncmp(line, "VmFlags:", 8)) {
            char* state = nullptr;
            for (char* flag = strtok_r(line + 8, " \t\n", &state); flag;
                 flag = strtok_r(nullptr, " \t\n", &state)) {
                if (!std::strcmp(flag, "bt")) protection |= kProtBti;
                if (!std::strcmp(flag, "mt")) protection |= kProtMte;
            }
            flagsFound = true;
            break;
        }
    }
    std::fclose(maps);
    return protection >= 0 && !flagsFound ? -ENOTSUP : protection;
}
} // namespace

Result SingleHandPatch::install() noexcept {
    if (address_)
        return {"patch-already-owned", -EALREADY};
    uintptr_t address = 0;
    ReturnPatch plan;
    if (const auto result = locate(address, plan); !result)
        return result;
    if (!address || plan.original == plan.replacement)
        return {}; // Exact signature absent (ordinary AOSP), or already an empty function on disk.
    const long pageSize = sysconf(_SC_PAGESIZE);
    if (pageSize <= 0 || (pageSize & (pageSize - 1)) || address % 4)
        return {"patch-page-layout", -EINVAL};
    const uintptr_t page = address & ~(static_cast<uintptr_t>(pageSize) - 1);
    const int protection = mappingProtection(page, pageSize);
    if (protection < 0)
        return {"patch-mapping-protection", protection};
    if (const int error = prepareSync())
        return {"patch-sync-core-unavailable", error};
    if (mprotect(reinterpret_cast<void*>(page), pageSize, protection | PROT_WRITE))
        return {"patch-mprotect-write", -errno};
    // Claim cleanup ownership even if CAS fails: page permissions changed.
    address_ = address;
    page_ = page;
    pageSize_ = pageSize;
    protection_ = protection;
    original_ = plan.original;
    replacement_ = plan.replacement;
    uint32_t expected = original_;
    written_ = __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(address_),
            &expected, replacement_, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    const int syncError = written_ ? syncCode(address_) : -ESTALE;
    const int protectError = mprotect(reinterpret_cast<void*>(page_), pageSize_, protection_) ? -errno : 0;
    if (syncError || protectError)
        return {syncError ? "patch-write-sync" : "patch-mprotect-restore", syncError ? syncError : protectError};
    if (__atomic_load_n(reinterpret_cast<uint32_t*>(address_), __ATOMIC_ACQUIRE) != replacement_)
        return {"patch-write-readback", -ESTALE};
    __android_log_print(ANDROID_LOG_INFO, "dfm_sf_composition",
            "single-hand return patch installed address=%p original=%08x replacement=%08x",
            reinterpret_cast<void*>(address_), original_, replacement_);
    return {};
}

Result SingleHandPatch::restore() noexcept {
    if (!address_)
        return {};
    if (written_) {
        if (mprotect(reinterpret_cast<void*>(page_), pageSize_, protection_ | PROT_WRITE))
            return {"patch-restore-mprotect-write", -errno};
        uint32_t expected = replacement_;
        const bool replaced = __atomic_compare_exchange_n(reinterpret_cast<uint32_t*>(address_),
                &expected, original_, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
        if (!replaced && expected != original_) {
            (void)mprotect(reinterpret_cast<void*>(page_), pageSize_, protection_);
            return {"patch-restore-code-conflict", -ESTALE};
        }
        written_ = false;
    }
    const int syncError = syncCode(address_);
    const int protectError = mprotect(reinterpret_cast<void*>(page_), pageSize_, protection_) ? -errno : 0;
    if (syncError || protectError)
        return {syncError ? "patch-restore-sync" : "patch-restore-protection", syncError ? syncError : protectError};
    __android_log_print(ANDROID_LOG_INFO, "dfm_sf_composition",
                        "single-hand return patch restored address=%p", reinterpret_cast<void*>(address_));
    address_ = 0;
    return {};
}
} // namespace sf_composition::detail
