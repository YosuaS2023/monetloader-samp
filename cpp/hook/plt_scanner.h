// plt_scanner.hpp
#pragma once

#include <cstdint>
#include <cstring>
#include <dlfcn.h>
#include <elf.h>
#include <link.h>

class plt_scanner {
public:
    plt_scanner() = default;

    // Dari alamat apapun yang ada di dalam library (mis. &fopen)
    static plt_scanner from_address(void* addr)
    {
        Dl_info info;
        if (!dladdr(addr, &info) || !info.dli_fbase)
            return {};
        plt_scanner s;
        s.init(static_cast<std::uintptr_t>(
            reinterpret_cast<std::uintptr_t>(info.dli_fbase)));
        return s;
    }

    // Dari nama library yang sudah ke-load (mis. "libc.so")
    // Dari nama library yang sudah ke-load — pakai dl_iterate_phdr,
    // tidak butuh dlinfo / RTLD_DI_LINKMAP.
    static plt_scanner from_name(const char* name)
    {
        struct ctx {
            const char* name;
            std::uintptr_t base;
        } c { name, 0 };

        dl_iterate_phdr(
            [](dl_phdr_info* info, std::size_t, void* data) -> int {
                auto* c = static_cast<ctx*>(data);
                if (!info->dlpi_name || !*info->dlpi_name)
                    return 0;   // skip main executable

                // Cocokkan basename-nya saja (hindari libc.so match libc.so.bak)
                const char* base = std::strrchr(info->dlpi_name, '/');
                base = base ? base + 1 : info->dlpi_name;

                if (std::strcmp(base, c->name) == 0) {
                    c->base = static_cast<std::uintptr_t>(info->dlpi_addr);
                    return 1;   // stop iterasi
                }
                return 0;
            },
            &c);

        plt_scanner s;
        if (c.base)
            s.init(c.base);
        return s;
    }

    // Dari link_map langsung (kalau kamu sudah punya)
    static plt_scanner from_link_map(const link_map* lm)
    {
        if (!lm)
            return {};
        plt_scanner s;
        s.init(static_cast<std::uintptr_t>(lm->l_addr));
        return s;
    }

    bool ok() const { return inited; }

    // Alamat GOT entry dari simbol `name`, atau 0 kalau tidak ditemukan.
    std::uintptr_t sym(const char* name) const
    {
        if (!inited || !name)
            return 0;

        auto* symbols = reinterpret_cast<ElfW(Sym)*>(&lib[symtab]);
        std::size_t index = 0;
        bool found = false;
        for (std::size_t i = 0; i < symcnt; ++i, ++symbols) {
            const char* n = reinterpret_cast<const char*>(&lib[strtab + symbols->st_name]);
            if (!std::strcmp(n, name)) {
                found = true;
                index = i;
                break;
            }
        }
        if (!found)
            return 0;

        if (reltype == DT_RELA) {
            auto* rela    = reinterpret_cast<ElfW(Rela)*>(&lib[relatab]);
            auto* jmprela = reinterpret_cast<ElfW(Rela)*>(&lib[jmpreltab]);

            for (std::size_t i = 0; i < relasize / sizeof(ElfW(Rela)); ++i, ++rela) {
                if (r_sym(rela->r_info) != index)
                    continue;
                return reinterpret_cast<std::uintptr_t>(&lib[rela->r_offset - min_va]);
            }
            for (std::size_t i = 0; i < jmprelsize / sizeof(ElfW(Rela)); ++i, ++jmprela) {
                if (r_sym(jmprela->r_info) != index)
                    continue;
                return reinterpret_cast<std::uintptr_t>(&lib[jmprela->r_offset - min_va]);
            }
        } else if (reltype == DT_REL) {
            auto* rel    = reinterpret_cast<ElfW(Rel)*>(&lib[reltab]);
            auto* jmprel = reinterpret_cast<ElfW(Rel)*>(&lib[jmpreltab]);

            for (std::size_t i = 0; i < relsize / sizeof(ElfW(Rel)); ++i, ++rel) {
                if (r_sym(rel->r_info) != index)
                    continue;
                return reinterpret_cast<std::uintptr_t>(&lib[rel->r_offset - min_va]);
            }
            for (std::size_t i = 0; i < jmprelsize / sizeof(ElfW(Rel)); ++i, ++jmprel) {
                if (r_sym(jmprel->r_info) != index)
                    continue;
                return reinterpret_cast<std::uintptr_t>(&lib[jmprel->r_offset - min_va]);
            }
        }

        return 0;
    }

private:
    static std::uint32_t r_sym(ElfW(Xword) info)
    {
#if defined(__LP64__) || defined(_LP64) || defined(__aarch64__)
        return static_cast<std::uint32_t>(ELF64_R_SYM(info));
#else
        return static_cast<std::uint32_t>(ELF32_R_SYM(info));
#endif
    }

    void init(std::uintptr_t base)
    {
        lib = reinterpret_cast<unsigned char*>(base);
        if (!lib)
            return;

        auto* hdr = reinterpret_cast<ElfW(Ehdr)*>(lib);
        if (hdr->e_ident[EI_MAG0] != ELFMAG0 ||
            hdr->e_ident[EI_MAG1] != ELFMAG1 ||
            hdr->e_ident[EI_MAG2] != ELFMAG2 ||
            hdr->e_ident[EI_MAG3] != ELFMAG3)
            return;

        ElfW(Addr) dyn_va = 0;
        min_va = ~static_cast<std::uintptr_t>(0);

        auto* pht = reinterpret_cast<ElfW(Phdr)*>(&lib[hdr->e_phoff]);
        for (std::size_t i = 0; i < hdr->e_phnum; ++i, ++pht) {
            if (pht->p_vaddr < min_va)
                min_va = pht->p_vaddr;
            if (pht->p_type == PT_DYNAMIC)
                dyn_va = pht->p_vaddr;
        }

        if (dyn_va == 0 || min_va == ~static_cast<std::uintptr_t>(0))
            return;

        ElfW(Dyn)* dyn = reinterpret_cast<ElfW(Dyn)*>(&lib[dyn_va - min_va]);

        for (; dyn->d_tag != DT_NULL; ++dyn) {
            switch (dyn->d_tag) {
            case DT_SYMTAB:   symtab     = dyn->d_un.d_ptr - min_va; break;
            case DT_HASH:     hashtab    = dyn->d_un.d_ptr - min_va; break;
            case DT_STRTAB:   strtab     = dyn->d_un.d_ptr - min_va; break;
            case DT_REL:      reltab     = dyn->d_un.d_ptr - min_va; break;
            case DT_RELSZ:    relsize    = dyn->d_un.d_val;          break;
            case DT_RELA:     relatab    = dyn->d_un.d_ptr - min_va; break;
            case DT_RELASZ:   relasize   = dyn->d_un.d_val;          break;
            case DT_JMPREL:   jmpreltab  = dyn->d_un.d_ptr - min_va; break;
            case DT_GNU_HASH: ghashtab   = dyn->d_un.d_ptr - min_va; break;
            case DT_PLTREL:   reltype    = dyn->d_un.d_val;          break;
            case DT_PLTRELSZ: jmprelsize = dyn->d_un.d_val;          break;
            default: break;
            }
        }

        if (!symtab || !strtab || !reltype
            || (reltype == DT_REL  && (!reltab  || !relsize))
            || (reltype == DT_RELA && (!relatab || !relasize))
            || !jmpreltab || !jmprelsize
            || (!hashtab && !ghashtab))
            return;

        // hitung jumlah simbol
        if (hashtab) {
            symcnt = reinterpret_cast<ElfW(Word)*>(&lib[hashtab])[1];
        } else {
            auto* g = reinterpret_cast<std::uint32_t*>(&lib[ghashtab]);
            auto nbuckets = g[0];
            auto* buckets = g + 4 + (g[2] * (sizeof(ElfW(Addr)) / sizeof(std::uint32_t)));

            std::uint32_t last = 0;
            for (std::uint32_t i = 0; i < nbuckets; ++i) {
                if (last < buckets[i])
                    last = buckets[i];
            }
            if (last == 0)
                return;

            last -= g[1];
            std::uint32_t* chain = buckets + nbuckets + last;
            do {
                ++last;
            } while (!(*chain++ & 1));

            symcnt = last;
        }

        inited = true;
    }

    unsigned char* lib = nullptr;
    std::uintptr_t min_va = 0;

    std::uintptr_t symtab     = 0;
    std::uintptr_t hashtab    = 0;
    std::uintptr_t strtab     = 0;
    std::uintptr_t reltab     = 0;
    std::uintptr_t relsize    = 0;
    std::uintptr_t relatab    = 0;
    std::uintptr_t relasize   = 0;
    std::uintptr_t jmpreltab  = 0;
    std::uintptr_t ghashtab   = 0;
    std::uintptr_t reltype    = 0;
    std::uintptr_t jmprelsize = 0;

    std::size_t symcnt = 0;
    bool inited = false;
};