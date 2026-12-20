#ifndef AEMU_EXAMPLE_COMMON_H
#define AEMU_EXAMPLE_COMMON_H

#include "plugins/aemu-plugin.h"

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <elf.h>
#include <fcntl.h>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr uint32_t LOONGARCH_IBAR_0X40 = 0x38728040;
constexpr uint32_t LOONGARCH_IBAR_0X41 = 0x38728041;

inline std::vector<std::string> split(const std::string& s, const std::string& delimiter) {
    size_t pos_start = 0, pos_end;
    const size_t delim_len = delimiter.length();
    std::string token;
    std::vector<std::string> res;
    while ((pos_end = s.find(delimiter, pos_start)) != std::string::npos) {
        token = s.substr(pos_start, pos_end - pos_start);
        pos_start = pos_end + delim_len;
        res.push_back(token);
    }
    res.push_back(s.substr(pos_start));
    return res;
}

inline bool split_option(const std::string& option, std::string* key, std::string* value) {
    size_t equals = option.find('=');
    if (equals == std::string::npos) {
        return false;
    }
    *key = option.substr(0, equals);
    *value = option.substr(equals + 1);
    return true;
}

inline bool parse_u64(const std::string& text, uint64_t* value) {
    if (text.empty() || text[0] == '-') {
        return false;
    }
    char* end = NULL;
    errno = 0;
    unsigned long long number = strtoull(text.c_str(), &end, 10);
    if (errno || !end || *end) {
        return false;
    }
    *value = number;
    return true;
}

inline FILE* open_file(const std::string& path, const char* mode) {
    FILE* file = fopen(path.c_str(), mode);
    if (!file) {
        perror(path.c_str());
    }
    return file;
}

inline bool loongarch_plugin_info(const AemuPluginInfo* info) {
    return info->abi == AEMU_PLUGIN_ABI && !strcmp(info->architecture, "loongarch64");
}

inline uint32_t le32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

inline bool loongarch_insn_word(const AemuPluginInsn* insn, uint32_t* word) {
    if (insn->length != sizeof(uint32_t)) {
        return false;
    }
    *word = le32(insn->bytes);
    return true;
}

inline bool is_loongarch_branch(uint32_t insn) {
    return (insn >> 26) >= 0x10 && (insn >> 26) <= 0x1b;
}

#define lsassert(cond)                                                  \
    do {                                                                \
        if (!(cond)) {                                                  \
            fprintf(stderr,                                             \
                    "\033[31m assertion failed in <%s> %s:%d \033[m\n", \
                    __func__, __FILE__, __LINE__);                      \
            abort();                                                    \
        }                                                               \
    } while (0)

#define lsassertm(cond, ...)                                                  \
    do {                                                                      \
        if (!(cond)) {                                                        \
            fprintf(stderr, "\033[31m assertion failed in <%s> %s:%d \033[m", \
                    __func__, __FILE__, __LINE__);                            \
            fprintf(stderr, __VA_ARGS__);                                     \
            abort();                                                          \
        }                                                                     \
    } while (0)

inline bool read_exact(int fd, uint64_t offset, void* buffer, size_t size) {
    uint8_t* out = static_cast<uint8_t*>(buffer);
    while (size) {
        ssize_t count = pread(fd, out, size, static_cast<off_t>(offset));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (!count) {
            return false;
        }
        out += count;
        offset += static_cast<uint64_t>(count);
        size -= static_cast<size_t>(count);
    }
    return true;
}

struct ElfSymbol {
    uint64_t start;
    uint64_t end;
    std::string name;
};

class ElfSymbols {
public:
    bool load(const char* filename) {
        symbols.clear();
        int fd = open(filename, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            perror(filename);
            return false;
        }
        struct stat st;
        bool ok = fstat(fd, &st) == 0 && st.st_size >= 0 && load_fd(fd, static_cast<uint64_t>(st.st_size));
        close(fd);
        if (!ok) {
            fprintf(stderr, "cannot load ELF symbols from %s\n", filename);
        }
        return ok;
    }

    int64_t find(uint64_t value) const {
        int64_t low = 0;
        int64_t high = static_cast<int64_t>(symbols.size()) - 1;
        while (low <= high) {
            int64_t mid = low + (high - low) / 2;
            if (value >= symbols[mid].start && value < symbols[mid].end) {
                return mid;
            }
            if (value < symbols[mid].start) {
                high = mid - 1;
            } else {
                low = mid + 1;
            }
        }
        return -1;
    }

    const char* name(int64_t index) const {
        return index < 0 ? "[unknown]" : symbols[index].name.c_str();
    }

private:
    bool load_fd(int fd, uint64_t file_size) {
        Elf64_Ehdr ehdr;
        if (!read_exact(fd, 0, &ehdr, sizeof(ehdr)) ||
            memcmp(ehdr.e_ident, ELFMAG, SELFMAG) != 0 ||
            ehdr.e_ident[EI_CLASS] != ELFCLASS64 ||
            ehdr.e_ident[EI_DATA] != ELFDATA2LSB ||
            ehdr.e_shentsize != sizeof(Elf64_Shdr) ||
            !ehdr.e_shnum ||
            ehdr.e_shoff > file_size ||
            static_cast<uint64_t>(ehdr.e_shnum) * sizeof(Elf64_Shdr) > file_size - ehdr.e_shoff) {
            return false;
        }
        std::vector<Elf64_Shdr> sections(ehdr.e_shnum);
        if (!read_exact(fd, ehdr.e_shoff, sections.data(), sections.size() * sizeof(sections[0]))) {
            return false;
        }
        for (size_t i = 0; i < sections.size(); i++) {
            const Elf64_Shdr& shdr = sections[i];
            if (shdr.sh_type != SHT_SYMTAB && shdr.sh_type != SHT_DYNSYM) {
                continue;
            }
            if (shdr.sh_link >= sections.size() || shdr.sh_size % sizeof(Elf64_Sym) ||
                shdr.sh_offset > file_size || shdr.sh_size > file_size - shdr.sh_offset) {
                return false;
            }
            const Elf64_Shdr& strshdr = sections[shdr.sh_link];
            if (strshdr.sh_offset > file_size || strshdr.sh_size > file_size - strshdr.sh_offset ||
                strshdr.sh_size > SIZE_MAX) {
                return false;
            }
            std::string strtab(strshdr.sh_size, '\0');
            if (!strtab.empty() &&
                !read_exact(fd, strshdr.sh_offset, &strtab[0], strtab.size())) {
                return false;
            }
            const size_t count = shdr.sh_size / sizeof(Elf64_Sym);
            std::vector<Elf64_Sym> entries(count);
            if (!entries.empty() &&
                !read_exact(fd, shdr.sh_offset, entries.data(), entries.size() * sizeof(entries[0]))) {
                return false;
            }
            for (size_t j = 0; j < entries.size(); j++) {
                const Elf64_Sym& sym = entries[j];
                if (sym.st_name >= strtab.size() || !sym.st_size ||
                    sym.st_value > UINT64_MAX - sym.st_size) {
                    continue;
                }
                const char* name = strtab.c_str() + sym.st_name;
                if (!memchr(name, 0, strtab.size() - sym.st_name)) {
                    continue;
                }
                symbols.push_back(ElfSymbol{sym.st_value, sym.st_value + sym.st_size, name});
            }
        }
        std::sort(symbols.begin(), symbols.end(), [](const ElfSymbol& left, const ElfSymbol& right) {
            if (left.start != right.start) {
                return left.start < right.start;
            }
            if (left.end != right.end) {
                return left.end < right.end;
            }
            return left.name < right.name;
        });
        return true;
    }

    std::vector<ElfSymbol> symbols;
};

} // namespace

#endif
