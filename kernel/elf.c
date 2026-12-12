/* elf.c - ELF64 装载器：校验头、按 PT_LOAD 逐段映射拷贝、拿 e_entry */

#include "elf.h"

#include "paging.h"
#include "vmm.h"   /* [ADD] M16：vmm_space_want() / VMM_WANT_WRITE */
#include "syscall64.h"  /* [N7] lx_mod_add：把装进来的段登记进模块表 */
#include "../fs/ramfs.h"   /* [N6] elf_load_node：从 ramfs 节点按页装大程序 */
#include "../mm/phys.h"
#include "../shell/shell.h"

/* [N7] 当前正在装载的模块名。崩溃行里的 `mod=?` 就是因为 chrome 走 execve
 * 由 elf_load_at 铺段、不经过 mmap 的文件分支，模块表里没有它。 */
const char *g_elf_cur_name = "?";

/* [N5.2c] ELF 装载器只会把 PT_LOAD 段放进低 64MB 窗口（解释器在 +0x300000），
 * 所以 touched 位图只需覆盖 VMM_USER_SPAN，16384 页 = 2048 字节，留在内核栈上。
 * 1GB arena 的堆区由 mmap/brk 按需处理，不走这里。 */
#define ELF_TOUCHED_PAGES  (VMM_USER_SPAN / VMM_PAGE_SIZE)
#define ELF_TOUCHED_BYTES  ((ELF_TOUCHED_PAGES + 7u) / 8u)

static int elf_touched_test(const uint8_t *bits, uint64_t page)
{
    return (bits[page >> 3] & (uint8_t)(1u << (page & 7u))) != 0u;
}

static void elf_touched_mark(uint8_t *bits, uint64_t page)
{
    bits[page >> 3] |= (uint8_t)(1u << (page & 7u));
}

/*
 * ELF64 的两个结构，按 System V ABI 的磁盘布局原样定义（不要压实、不要加 packed：
 * 这个布局天然是对齐的，sizeof 应当正好是 64 / 56 字节，下面有编译期断言）。
 */
typedef struct {
    uint8_t  e_ident[16];   /* 0x7f 'E' 'L' 'F' / class / data / version */
    uint16_t e_type;        /* 2 = ET_EXEC */
    uint16_t e_machine;     /* 0x3E = EM_X86_64 */
    uint32_t e_version;
    uint64_t e_entry;       /* 入口虚拟地址 */
    uint64_t e_phoff;       /* 程序头表在文件里的偏移 */
    uint64_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;   /* 必须是 56 */
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
} elf64_ehdr_t;

typedef struct {
    uint32_t p_type;        /* 1 = PT_LOAD */
    uint32_t p_flags;       /* bit2 = R, bit1 = W, bit0 = X */
    uint64_t p_offset;      /* 文件内偏移 */
    uint64_t p_vaddr;       /* 目标虚拟地址（本内核不用 p_paddr） */
    uint64_t p_paddr;
    uint64_t p_filesz;      /* 文件里实际有多少字节要拷 */
    uint64_t p_memsz;       /* 内存里占多少（> filesz 的部分是 .bss，要清零） */
    uint64_t p_align;
} elf64_phdr_t;

/* 布局不符就编译失败 ， 这类错在运行时表现为"读出来的字段全是垃圾"，极难查。 */
typedef char elf_ehdr_size_check[(sizeof(elf64_ehdr_t) == 64u) ? 1 : -1];
typedef char elf_phdr_size_check[(sizeof(elf64_phdr_t) == 56u) ? 1 : -1];

typedef struct {
    int64_t  d_tag;
    uint64_t d_val;
} elf64_dyn_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
    int64_t  r_addend;
} elf64_rela_t;

typedef struct {
    uint64_t r_offset;
    uint64_t r_info;
} elf64_rel_t;

typedef char elf_dyn_size_check[(sizeof(elf64_dyn_t) == 16u) ? 1 : -1];
typedef char elf_rela_size_check[(sizeof(elf64_rela_t) == 24u) ? 1 : -1];
typedef char elf_rel_size_check[(sizeof(elf64_rel_t) == 16u) ? 1 : -1];

#define PT_LOAD     1u
#define PT_DYNAMIC  2u
#define PT_INTERP   3u
#define ET_EXEC     2u
#define ET_DYN      3u
#define EM_X86_64   0x3Eu
#define ELFCLASS64  2u
#define ELFDATA2LSB 1u

/* N4：x86_64 动态表里内核当前能自己处理的项。 */
#define DT_NULL      0u
#define DT_NEEDED    1u
#define DT_PLTRELSZ  2u
#define DT_RELA      7u
#define DT_RELASZ    8u
#define DT_RELAENT   9u
#define DT_REL       17u
#define DT_RELSZ     18u
#define DT_RELENT    19u
#define DT_PLTREL    20u
#define DT_JMPREL    23u
#define DT_RELACOUNT 0x6FFFFFF9u
#define DT_RELR      0x24u
#define DT_RELRSZ    0x23u
#define DT_FLAGS_1   0x6FFFFFFBu

#define R_X86_64_RELATIVE 8u
#define R_X86_64_IRELATIVE 37u

#define PAGE_MASK_4K 0xFFFULL

static const char *g_elf_err;

const char *elf_last_error(void)
{
    return (g_elf_err != (const char *)0) ? g_elf_err : "ok";
}

static void fail(const char *why)
{
    g_elf_err = why;
}

/* freestanding：不能调 memcpy/memset，自己来（-nostdlib，编译器也可能不内联）。 */
static void copy_bytes(uint8_t *dst, const uint8_t *src, uint64_t n)
{
    uint64_t i;

    for (i = 0u; i < n; ++i) {
        dst[i] = src[i];
    }
}

static void zero_bytes(uint8_t *dst, uint64_t n)
{
    uint64_t i;

    for (i = 0u; i < n; ++i) {
        dst[i] = 0u;
    }
}

/* N4：在目标地址空间里按 8 字节读写。页面用恒等映射，所以 pa 可以直接解引用。
 * 只用于动态表/重定位表这种必然落在已装入 PT_LOAD 页里的结构。 */
static int image_read_u64(vmm_space_t *space, uint64_t va, uint64_t *out)
{
    uint64_t pa;
    uint64_t off;

    if (space == (vmm_space_t *)0 || out == (uint64_t *)0) {
        return -1;
    }
    off = va & (VMM_PAGE_SIZE - 1u);
    if (off > VMM_PAGE_SIZE - 8u) {
        return -1;
    }
    pa = vmm_probe(space, va & ~(VMM_PAGE_SIZE - 1u));
    if (pa == 0u) {
        return -1;
    }
    *out = *(const uint64_t *)(uintptr_t)(pa + off);
    return 0;
}

static int image_write_u64(vmm_space_t *space, uint64_t va, uint64_t value)
{
    uint64_t pa;
    uint64_t off;

    if (space == (vmm_space_t *)0) {
        return -1;
    }
    off = va & (VMM_PAGE_SIZE - 1u);
    if (off > VMM_PAGE_SIZE - 8u) {
        return -1;
    }
    pa = vmm_probe(space, va & ~(VMM_PAGE_SIZE - 1u));
    if (pa == 0u) {
        return -1;
    }
    *(uint64_t *)(uintptr_t)(pa + off) = value;
    return 0;
}

/* 把动态段里的一张 RELA/REL 表逐条处理。只接受 R_X86_64_RELATIVE；
 * GLOB_DAT / JUMP_SLOT / IRELATIVE 都要 ld.so 或符号表，先记成 unsupported。 */
static int apply_rela_table(vmm_space_t *space, uint64_t table_va, uint64_t bytes,
                            uint64_t bias, elf_image_t *img)
{
    uint64_t off;
    uint64_t count;

    if (bytes == 0u) {
        return 0;
    }
    if ((bytes % sizeof(elf64_rela_t)) != 0u) {
        fail("DT_RELASZ is not a multiple of 24");
        return -1;
    }
    count = bytes / sizeof(elf64_rela_t);
    for (off = 0u; off < count; ++off) {
        elf64_rela_t rel;
        uint32_t type;
        uint64_t target;
        uint64_t value;

        if (image_read_u64(space, table_va + off * 24u + 0u, &rel.r_offset) != 0 ||
            image_read_u64(space, table_va + off * 24u + 8u, &rel.r_info) != 0 ||
            image_read_u64(space, table_va + off * 24u + 16u, (uint64_t *)(void *)&rel.r_addend) != 0) {
            fail("relocation table is not mapped");
            return -1;
        }
        type = (uint32_t)(rel.r_info & 0xFFFFFFFFu);
        if (type == R_X86_64_RELATIVE) {
            target = bias + rel.r_offset;
            value = bias + (uint64_t)rel.r_addend;
            if (image_write_u64(space, target, value) != 0) {
                fail("relative relocation target is not mapped");
                return -1;
            }
            ++img->relocs;
        } else if (type == R_X86_64_IRELATIVE) {
            /* 先把 ifunc 解析器地址填进槽位；ld.so 自己会在合适的时候调用它。 */
            target = bias + rel.r_offset;
            value = bias + (uint64_t)rel.r_addend;
            if (image_write_u64(space, target, value) != 0) {
                fail("IRELATIVE target is not mapped");
                return -1;
            }
            ++img->relocs;
        } else {
            ++img->unsupported_relocs;
        }
    }
    return 0;
}

/* [N4.2b2b2] DT_RELR：ld.so 用这种紧凑格式给自己和 libc 做相对重定位。
 * 每个 entry 最高位=1 时是位图（低位地址 + 64 个 8 字节槽），否则是一个直接地址。 */
static int apply_relr_table(vmm_space_t *space, uint64_t table_va, uint64_t bytes,
                            uint64_t bias, elf_image_t *img)
{
    uint64_t count;
    uint64_t i;
    uint64_t where = 0u;

    if (bytes == 0u) {
        return 0;
    }
    if ((bytes % 8u) != 0u) {
        fail("DT_RELRSZ is not a multiple of 8");
        return -1;
    }
    count = bytes / 8u;
    for (i = 0u; i < count; ++i) {
        uint64_t entry;
        if (image_read_u64(space, table_va + i * 8u, &entry) != 0) {
            fail("RELR table is not mapped");
            return -1;
        }
        if ((entry & 1u) == 0u) {
            where = entry;
            if (image_write_u64(space, bias + where, bias + where) != 0) {
                fail("RELR target is not mapped");
                return -1;
            }
            ++img->relocs;
            where += 8u;
        } else {
            uint64_t bits = entry >> 1;
            uint32_t bit;
            for (bit = 0u; bit < 63u; ++bit) {
                uint64_t target;
                if ((bits & (1ull << bit)) == 0u) {
                    continue;
                }
                target = bias + where + (uint64_t)bit * 8u;
                if (image_write_u64(space, target, target) != 0) {
                    fail("RELR bitmap target is not mapped");
                    return -1;
                }
                ++img->relocs;
            }
            where += 63u * 8u;
        }
    }
    return 0;
}

static int apply_rel_table(vmm_space_t *space, uint64_t table_va, uint64_t bytes,
                           uint64_t bias, elf_image_t *img)
{
    uint64_t count;
    uint64_t off;

    if (bytes == 0u) {
        return 0;
    }
    if ((bytes % sizeof(elf64_rel_t)) != 0u) {
        fail("DT_RELSZ is not a multiple of 16");
        return -1;
    }
    count = bytes / sizeof(elf64_rel_t);
    for (off = 0u; off < count; ++off) {
        elf64_rel_t rel;
        uint32_t type;
        uint64_t target;
        uint64_t addend;

        if (image_read_u64(space, table_va + off * 16u + 0u, &rel.r_offset) != 0 ||
            image_read_u64(space, table_va + off * 16u + 8u, &rel.r_info) != 0) {
            fail("REL table is not mapped");
            return -1;
        }
        type = (uint32_t)(rel.r_info & 0xFFFFFFFFu);
        if (type == R_X86_64_RELATIVE) {
            target = bias + rel.r_offset;
            if (image_read_u64(space, target, &addend) != 0 ||
                image_write_u64(space, target, bias + addend) != 0) {
                fail("REL relative target is not mapped");
                return -1;
            }
            ++img->relocs;
        } else {
            ++img->unsupported_relocs;
        }
    }
    return 0;
}

/* 解析 PT_DYNAMIC。static PIE 的重定位表也在这里，装载完段之后、进 ring3 之前处理。 */
static int apply_dynamic(vmm_space_t *space, const uint8_t *blob, uint64_t size,
                         const elf64_ehdr_t *eh, uint64_t bias, int is_interp,
                         elf_image_t *img)
{
    const elf64_phdr_t *dyn_ph = (const elf64_phdr_t *)0;
    const elf64_dyn_t *dyn;
    uint64_t dyn_bytes;
    uint64_t i;
    uint64_t rela = 0u;
    uint64_t relasz = 0u;
    uint64_t rel = 0u;
    uint64_t relsz = 0u;
    uint64_t jmprel = 0u;
    uint64_t pltrelsz = 0u;
    uint64_t relr = 0u;
    uint64_t relrsz = 0u;
    uint32_t has_needed = 0u;
    uint32_t has_relr = 0u;

    for (i = 0u; i < (uint64_t)eh->e_phnum; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + i * sizeof(elf64_phdr_t));
        if (ph->p_type == PT_DYNAMIC) {
            dyn_ph = ph;
            break;
        }
    }
    if (dyn_ph == (const elf64_phdr_t *)0) {
        return 0;   /* 没有动态段：普通 ET_EXEC / 静态 ET_DYN 不需要重定位 */
    }
    if (dyn_ph->p_offset + dyn_ph->p_filesz > size ||
        (dyn_ph->p_filesz % sizeof(elf64_dyn_t)) != 0u) {
        fail("PT_DYNAMIC outside the file or misaligned");
        return -1;
    }
    dyn = (const elf64_dyn_t *)(const void *)(blob + dyn_ph->p_offset);
    dyn_bytes = dyn_ph->p_filesz / sizeof(elf64_dyn_t);

    for (i = 0u; i < dyn_bytes; ++i) {
        switch ((uint32_t)dyn[i].d_tag) {
        case DT_NULL:      i = dyn_bytes; break;
        case DT_NEEDED:    has_needed = 1u; break;
        case DT_RELA:      rela = dyn[i].d_val; break;
        case DT_RELASZ:    relasz = dyn[i].d_val; break;
        case DT_REL:       rel = dyn[i].d_val; break;
        case DT_RELSZ:     relsz = dyn[i].d_val; break;
        case DT_JMPREL:    jmprel = dyn[i].d_val; break;
        case DT_PLTRELSZ:  pltrelsz = dyn[i].d_val; break;
        case DT_RELR:      relr = dyn[i].d_val; has_relr = 1u; break;
        case DT_RELRSZ:    relrsz = dyn[i].d_val; break;
        case DT_RELACOUNT: break;   /* 只是优化提示，逐条扫描即可 */
        default: break;
        }
        if (i == dyn_bytes) {
            break;   /* DT_NULL 已经把 i 推到末尾，不要再读下一项 */
        }
    }

    if (has_needed != 0u && img->has_interp == 0u && is_interp == 0) {
        fail("DT_NEEDED needs a dynamic linker (N4.2)");
        return -1;
    }
    if (jmprel != 0u && pltrelsz != 0u && img->has_interp == 0u && is_interp == 0) {
        fail("PLT relocations need a dynamic linker (N4.2)");
        return -1;
    }
    /* 真 ld.so（带 DT_RELR）会自己从 _dl_start 开始做重定位。
     * 内核如果再替它做一遍，RELATIVE 会被加两次基址，_rtld_global_ro 里的函数指针就飞了。 */
    if (is_interp != 0 && has_relr != 0u) {
        return 0;
    }
    if (rela != 0u && relasz != 0u) {
        if (apply_rela_table(space, bias + rela, relasz, bias, img) != 0) {
            return -1;
        }
    }
    if (rel != 0u && relsz != 0u) {
        if (apply_rel_table(space, bias + rel, relsz, bias, img) != 0) {
            return -1;
        }
    }
    if (relr != 0u && relrsz != 0u) {
        if (apply_relr_table(space, bias + relr, relrsz, bias, img) != 0) {
            return -1;
        }
    }
    if (img->unsupported_relocs != 0u && img->has_interp == 0u && is_interp == 0) {
        fail("symbol/IRELATIVE relocations need a dynamic linker (N4.2)");
        return -1;
    }
    return 0;
}

/* 紧凑十六进制：0x40000000 而不是 0x0000000040000000 ， VGA 只有 80 列，
 * 满宽 18 个字符会把后面的字段挤到折行，反而看不清。 */
static void show_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char rev[16];
    char buf[19];
    uint32_t n = 0u;
    uint32_t i;

    if (value == 0u) {
        sh_print(SH_PLAIN, "0x0");
        return;
    }
    while (value != 0u && n < 16u) {
        rev[n] = digits[value & 0xFu];
        value >>= 4;
        ++n;
    }
    buf[0] = '0';
    buf[1] = 'x';
    for (i = 0u; i < n; ++i) {
        buf[2u + i] = rev[n - 1u - i];
    }
    buf[2u + n] = '\0';
    sh_print(SH_PLAIN, buf);
}

void elf_report(const uint8_t *blob, uint64_t size)
{
    const elf64_ehdr_t *eh = (const elf64_ehdr_t *)(const void *)blob;
    uint32_t i;

    if (size < sizeof(elf64_ehdr_t)) {
        sh_println(SH_ERR, "  elf: blob too small to even hold an ELF header");
        return;
    }

    sh_print(SH_PLAIN, "  magic     : ");
    sh_print(SH_PLAIN, "7f 45 4c 46 (\\x7fELF)   class=");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_ident[4]);
    sh_println(SH_PLAIN, " (2=ELF64)");
    sh_print(SH_PLAIN, "  data      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_ident[5]);
    sh_print(SH_PLAIN, " (1=little endian)    version=");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_version);
    sh_newline();
    sh_print(SH_PLAIN, "  type      : ");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_type);
    sh_print(SH_PLAIN, " (2=ET_EXEC, 3=ET_DYN)  machine=");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_machine);
    sh_println(SH_PLAIN, " (0x3e=EM_X86_64)");
    sh_print(SH_PLAIN, "  entry     : ");
    show_hex(eh->e_entry);
    sh_newline();
    sh_print(SH_PLAIN, "  phoff     : ");
    show_hex(eh->e_phoff);
    sh_print(SH_PLAIN, "   phnum=");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_phnum);
    sh_print(SH_PLAIN, "   phentsize=");
    sh_print_u32(SH_PLAIN, (uint32_t)eh->e_phentsize);
    sh_newline();

    for (i = 0u; i < (uint32_t)eh->e_phnum && i < ELF_MAX_PHDRS; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + (uint64_t)i * sizeof(elf64_phdr_t));

        sh_print(SH_PLAIN, "  phdr ");
        sh_print_u32(SH_PLAIN, i);
        sh_print(SH_PLAIN, "     : type=");
        if (ph->p_type != PT_LOAD) {
            show_hex(ph->p_type);
            sh_print(SH_PLAIN, (ph->p_type == 0x6474E551u)
                                   ? " PT_GNU_STACK (ignored)"
                                   : " (not PT_LOAD, ignored)");
            sh_newline();
            continue;
        }
        sh_print(SH_PLAIN, "1 PT_LOAD  flags=");
        sh_print_u32(SH_PLAIN, ph->p_flags & 7u);
        sh_print(SH_PLAIN, " (");
        sh_print(SH_PLAIN, ((ph->p_flags & 4u) != 0u) ? "R" : "-");
        sh_print(SH_PLAIN, ((ph->p_flags & 2u) != 0u) ? "W" : "-");
        sh_print(SH_PLAIN, ((ph->p_flags & 1u) != 0u) ? "X" : "-");
        sh_println(SH_PLAIN, ")");
        sh_print(SH_PLAIN, "            vaddr=");
        show_hex(ph->p_vaddr);
        sh_print(SH_PLAIN, "  filesz=");
        show_hex(ph->p_filesz);
        sh_print(SH_PLAIN, "  memsz=");
        show_hex(ph->p_memsz);
        sh_newline();
    }
}

int elf_load_at(vmm_space_t *space, const uint8_t *blob, uint64_t size,
                uint64_t base_hint, int is_interp, elf_image_t *img)
{
    const elf64_ehdr_t *eh = (const elf64_ehdr_t *)(const void *)blob;
    /* [N5.2] 位图标记“这一次装载里哪些页已经被清过”，避免同一页被两个段重复清。 */
    uint8_t touched[ELF_TOUCHED_BYTES];
    uint64_t bias = 0u;
    uint32_t i;
    uint32_t has_interp = 0u;

    if (space == (vmm_space_t *)0 || blob == (const uint8_t *)0 || img == (elf_image_t *)0) {
        fail("bad argument");
        return -1;
    }
    if (size < sizeof(elf64_ehdr_t)) {
        fail("file shorter than an ELF header");
        return -1;
    }
    if (eh->e_ident[0] != 0x7Fu || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F') {
        fail("not an ELF file (bad magic)");
        return -1;
    }
    if (eh->e_ident[4] != ELFCLASS64) {
        fail("not ELFCLASS64 (32-bit or corrupt)");
        return -1;
    }
    if (eh->e_ident[5] != ELFDATA2LSB) {
        fail("not little endian");
        return -1;
    }
    if (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) {
        fail("not ET_EXEC or ET_DYN (PIE)");
        return -1;
    }
    if (eh->e_machine != EM_X86_64) {
        fail("not EM_X86_64");
        return -1;
    }
    if (eh->e_phentsize != sizeof(elf64_phdr_t)) {
        fail("unexpected e_phentsize");
        return -1;
    }
    if (eh->e_phnum == 0u || eh->e_phnum > ELF_MAX_PHDRS) {
        fail("e_phnum out of range");
        return -1;
    }
    if (eh->e_phoff + (uint64_t)eh->e_phnum * sizeof(elf64_phdr_t) > size) {
        fail("program header table outside the file");
        return -1;
    }
    if (eh->e_type == ET_DYN) {
        /* PIE/共享库：链接时从 0 开始，按调用者给的 base 装。
         * 以前固定装 0x40000000，装第二个 ET_DYN 就会和 main 重叠。 */
        if ((base_hint & PAGE_MASK_4K) != 0u ||
            base_hint < VMM_USER_BASE ||
            base_hint >= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
            fail("ET_DYN base outside the user window");
            return -1;
        }
        bias = base_hint;
        if (eh->e_entry >= VMM_USER_ARENA_SPAN ||
            base_hint + eh->e_entry >= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
            fail("PIE entry point outside the user window");
            return -1;
        }
    } else {
        if (eh->e_entry < VMM_USER_BASE ||
            eh->e_entry >= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
            fail("entry point outside the user window");
            return -1;
        }
    }

    zero_bytes((uint8_t *)(void *)touched, (uint64_t)sizeof(touched));

    img->entry = bias + eh->e_entry;
    img->segments = 0u;
    img->pages = 0u;
    img->file_bytes = 0u;
    img->mem_bytes = 0u;
    img->has_bss = 0u;
    img->demand_pages = 0u;   /* [M16] */
    img->is_pie = (eh->e_type == ET_DYN) ? 1u : 0u;
    img->relocs = 0u;
    img->unsupported_relocs = 0u;
    img->load_bias = bias;
    img->phdr = 0u;
    img->phent = (uint32_t)sizeof(elf64_phdr_t);
    img->phnum = (uint32_t)eh->e_phnum;
    img->has_interp = 0u;
    img->interp[0] = '\0';
    img->load_base = 0u;
    img->main_entry = img->entry;
    img->interp_base = 0u;
    img->interp_entry = 0u;

    /* AT_PHDR 不是文件偏移，而是程序头表装进内存后的虚拟地址：
     * 找到包含 e_phoff 的 PT_LOAD，用它做 offset -> vaddr 的映射。 */
    for (i = 0u; i < (uint32_t)eh->e_phnum; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + (uint64_t)i * sizeof(elf64_phdr_t));
        if (ph->p_type == PT_LOAD && eh->e_phoff >= ph->p_offset &&
            eh->e_phoff < ph->p_offset + ph->p_filesz) {
            img->phdr = bias + ph->p_vaddr + (eh->e_phoff - ph->p_offset);
            break;
        }
    }

    /* [N7] 把每个 PT_LOAD 登记进模块表：va 区间 + 文件偏移。
     * 这样崩在 chrome 自己身上时，崩溃行也能给出 `chrome-headless-shell+0x...`。 */
    for (i = 0u; i < (uint32_t)eh->e_phnum; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + (uint64_t)i * sizeof(elf64_phdr_t));
        if (ph->p_type == PT_LOAD) {
            lx_mod_add(g_elf_cur_name, bias + ph->p_vaddr, ph->p_memsz, ph->p_offset,
                       (ph->p_vaddr >= ph->p_offset) ? (ph->p_vaddr - ph->p_offset) : 0u);
        }
    }

    /* N4：PT_INTERP 的装载是下一小步（需要同时映射 ld.so 和共享库），
     * 这里先识别并明确拒绝，不能让动态可执行文件悄悄跑错。 */
    for (i = 0u; i < (uint32_t)eh->e_phnum; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + (uint64_t)i * sizeof(elf64_phdr_t));
        if (ph->p_type == PT_INTERP) {
            uint64_t n = ph->p_filesz;
            uint32_t j;
            if (n >= sizeof(img->interp)) {
                n = sizeof(img->interp) - 1u;
            }
            for (j = 0u; j < (uint32_t)n; ++j) {
                img->interp[j] = (char)blob[ph->p_offset + j];
            }
            img->interp[n] = '\0';
            has_interp = 1u;
            img->has_interp = 1u;
        }
    }
    if (has_interp != 0u) {
        /* N4.2b：PT_INTERP 由 task_create_elf_dyn() 装载另一个 blob；
         * 这里只负责把路径记下来，不假装已经能跑动态 glibc。 */
    }

    for (i = 0u; i < (uint32_t)eh->e_phnum; ++i) {
        const elf64_phdr_t *ph =
            (const elf64_phdr_t *)(const void *)(blob + eh->e_phoff
                                                 + (uint64_t)i * sizeof(elf64_phdr_t));
        uint64_t seg_start;
        uint64_t seg_end;
        uint64_t va;

        if (ph->p_type != PT_LOAD || ph->p_memsz == 0u) {
            continue;   /* PT_GNU_STACK / PT_NOTE 之类，本版不处理 */
        }
        if (ph->p_offset + ph->p_filesz > size) {
            fail("PT_LOAD extends past end of file");
            return -1;
        }
        if (eh->e_type == ET_DYN) {
            if ((ph->p_vaddr & ~PAGE_MASK_4K) + ph->p_memsz +
                    PAGE_MASK_4K + 1u > VMM_USER_ARENA_SPAN ||
                (bias - VMM_USER_BASE) + (ph->p_vaddr & ~PAGE_MASK_4K) +
                    ph->p_memsz + PAGE_MASK_4K + 1u > VMM_USER_ARENA_SPAN) {
                fail("PIE PT_LOAD outside the user window");
                return -1;
            }
        } else if (ph->p_vaddr < VMM_USER_BASE ||
                   ph->p_vaddr + ph->p_memsz > VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
            fail("PT_LOAD outside the user window");
            return -1;
        }

        /* 按页覆盖 [vaddr, vaddr+memsz)，第一页和最后一页都要向下/向上取整。
         * seg_start 是"装到本进程后的虚拟地址"，seg_va 才是链接时的地址。 */
        seg_start = bias + (ph->p_vaddr & ~PAGE_MASK_4K);
        seg_end = bias + ((ph->p_vaddr + ph->p_memsz + PAGE_MASK_4K) & ~PAGE_MASK_4K);
        if (img->load_base == 0u || seg_start < img->load_base) {
            img->load_base = seg_start;
        }

        for (va = seg_start; va < seg_end; va += VMM_PAGE_SIZE) {
            const uint32_t index = (uint32_t)((va - VMM_USER_BASE) >> 12);
            const uint64_t seg_va = va - bias;
            const int in_bitmap = (index < (uint32_t)ELF_TOUCHED_PAGES) ? 1 : 0;
            uint64_t pa;
            uint8_t *page;
            uint64_t copy_from;
            uint64_t copy_to;
            uint64_t zero_from;
            uint64_t zero_to;
            uint64_t have_from;
            uint64_t have_to;

            if (index >= (uint32_t)ELF_TOUCHED_PAGES) {
                /* [N6] touched 位图只有 64MB 的账（ELF_TOUCHED_PAGES），而 ld.so
                 * 这样的解释器会被装到 1GB arena 的高区（0x7F000000）。位图装不下
                 * 不代表地址非法：这类页只属于一个独立装载的镜像，不存在"相邻段
                 * 共享同一页"的问题，按"每页都分配 + 都清零"的保守路径走即可。
                 * 以前这里直接 fail 成 "PT_LOAD is outside the user address window"，
                 * 把位图溢出误报成了地址窗口越界。 */
            }
            pa = vmm_probe(space, va);
            /* [ADD] M16：这一页有没有来自文件的内容？
             * have_from/have_to 是"本页 ∩ [p_vaddr, p_vaddr+p_filesz)" 的区间，
             * 空区间（have_to <= have_from）就是纯 .bss 页 ， 它的内容只有"零"。 */
            have_from = (seg_va > ph->p_vaddr) ? seg_va : ph->p_vaddr;
            have_to = seg_va + VMM_PAGE_SIZE;
            if (have_to > ph->p_vaddr + ph->p_filesz) {
                have_to = ph->p_vaddr + ph->p_filesz;
            }

            /*
             * [M16] 纯 .bss 页走"按需"这条路：不分配帧、不清零，只在
             * desire[] 里记一笔"这一段将来要可写"。用户第一次读写它时才会
             * #PF，vmm_page_fault() 那一刻才给一帧（分配器返回的帧本身就是零）。
             * 这就是为什么装载 64KB 的 .bss 程序不用真的付 64KB 物理内存。
             */
            if (in_bitmap && pa == 0u && !elf_touched_test(touched, index) && have_to <= have_from) {
                if (vmm_space_want(space, va, VMM_PAGE_SIZE, VMM_WANT_WRITE) == 0) {
                    /* 注意：不加 img->pages ， 这一页并没有被映射，
                     * 它只是"将来会存在"。mapped 与 on-demand 是两个账本。 */
                    if (img->demand_pages == 0u) {
                        img->has_bss = 1u;
                    }
                    ++img->demand_pages;
                    continue;   /* 这一页到此为止：不分配、不拷贝 */
                }
            }

            if (pa == 0u) {
                /* 首次访问这一页：向页帧分配器要一帧并映射（这就是"按页装入"）。 */
                pa = (uint64_t)(uintptr_t)phys_alloc_frame();
                if (pa == 0u) {
                    fail("out of physical frames while loading");
                    return -1;
                }
                if (vmm_map_4k(space, va, pa, 1) != 0) {
                    fail("vmm_map_4k failed (address outside the window?)");
                    return -1;
                }
            }
            /* 计数按"这段镜像覆盖了几页"算，而不是"这次新申请了几帧"：
             * 重复装载（复用同一个地址空间）时，页早就映射好了，但镜像依然覆盖它。 */
            ++img->pages;

            page = (uint8_t *)(uintptr_t)pa;   /* 恒等映射：物理地址可直接写 */

            /* 同一页可能被相邻段共享：只在本次装载里第一次碰到它时清零，
             * 否则会把前一个段刚拷进去的内容抹掉。 */
            if (!in_bitmap || !elf_touched_test(touched, index)) {
                zero_bytes(page, VMM_PAGE_SIZE);
                if (in_bitmap) {
                    elf_touched_mark(touched, index);
                }
            }

            /* 1) 把文件里的 p_filesz 字节按页切段拷进去 */
            copy_from = (seg_va > ph->p_vaddr) ? seg_va : ph->p_vaddr;
            copy_to = seg_va + VMM_PAGE_SIZE;
            if (copy_to > ph->p_vaddr + ph->p_filesz) {
                copy_to = ph->p_vaddr + ph->p_filesz;
            }
            if (copy_to > copy_from) {
                copy_bytes(page + (copy_from - seg_va),
                           blob + ph->p_offset + (copy_from - ph->p_vaddr),
                           copy_to - copy_from);
            }

            /* 2) p_memsz 超出 p_filesz 的部分（.bss）清零 */
            zero_from = seg_va;
            if (zero_from < ph->p_vaddr + ph->p_filesz) {
                zero_from = ph->p_vaddr + ph->p_filesz;
            }
            zero_to = seg_va + VMM_PAGE_SIZE;
            if (zero_to > ph->p_vaddr + ph->p_memsz) {
                zero_to = ph->p_vaddr + ph->p_memsz;
            }
            if (zero_to > zero_from) {
                zero_bytes(page + (zero_from - seg_va), zero_to - zero_from);
            }
        }

        ++img->segments;
        img->file_bytes += (uint32_t)ph->p_filesz;
        img->mem_bytes += (uint32_t)ph->p_memsz;
        if (ph->p_memsz > ph->p_filesz) {
            img->has_bss = 1u;
        }
    }

    if (img->segments == 0u) {
        fail("no PT_LOAD segment");
        return -1;
    }

    /* N4：static PIE 的 .rela.dyn 必须在进 ring3 前落到内存里；
     * 这一步只处理相对重定位，真正的 ld.so 是 N4.2。 */
    if (apply_dynamic(space, blob, size, eh, bias, is_interp, img) != 0) {
        return -1;
    }

    g_elf_err = "ok";
    return 0;
}

int elf_load_into(vmm_space_t *space, const uint8_t *blob, uint64_t size,
                  elf_image_t *img)
{
    return elf_load_at(space, blob, size, VMM_USER_BASE, 0, img);
}

/* [N6] 大程序（chrome 216MB）的装载路径：只按 PT_LOAD 登记文件 VMA。
 * 与 elf_load_at 的区别：
 *   1. 不逐页 phys_alloc + 拷贝（那个会一次性吃掉 216MB 物理内存）；
 *   2. 不用 touched 位图（它只覆盖 64MB 窗口，chrome 段有 216MB 会越界）；
 *   3. base 检查放宽到 1GB arena（VMM_USER_ARENA_SPAN），不再限制在 64MB。 */
static int elf_node_read_page(void *node, uint64_t off, uint8_t *buf, uint64_t len)
{
    uint64_t got = 0u;

    if (node == (void *)0) {
        return -1;
    }
    if (ramfs_node_read_at((ramfs_node_t *)node, off, buf, len, &got) != RAMFS_OK) {
        return -1;
    }
    return (int)got;
}

int elf_load_node(vmm_space_t *space, struct ramfs_node *node, uint64_t base_hint,
                  elf_image_t *img)
{
    elf64_ehdr_t eh;
    elf64_phdr_t ph;
    uint64_t got = 0u;
    uint64_t bias = 0u;
    uint32_t i;

    if (space == (vmm_space_t *)0 || node == (struct ramfs_node *)0 ||
        img == (elf_image_t *)0) {
        g_elf_err = "bad argument";
        return -1;
    }
    if (node->size < (uint64_t)sizeof(elf64_ehdr_t)) {
        g_elf_err = "file shorter than an ELF header";
        return -1;
    }
    if (ramfs_node_read_at(node, 0u, (uint8_t *)(void *)&eh, sizeof(eh), &got) !=
            RAMFS_OK || got < (uint64_t)sizeof(eh)) {
        g_elf_err = "cannot read the ELF header from the node";
        return -1;
    }
    if (eh.e_ident[0] != 0x7Fu || eh.e_ident[1] != 'E' ||
        eh.e_ident[2] != 'L' || eh.e_ident[3] != 'F') {
        g_elf_err = "not an ELF file (bad magic)";
        return -1;
    }
    if (eh.e_ident[4] != ELFCLASS64 || eh.e_ident[5] != ELFDATA2LSB) {
        g_elf_err = "not ELFCLASS64 little endian";
        return -1;
    }
    if (eh.e_machine != EM_X86_64 || eh.e_phentsize != sizeof(elf64_phdr_t)) {
        g_elf_err = "not EM_X86_64 or bad e_phentsize";
        return -1;
    }
    if (eh.e_type != ET_EXEC && eh.e_type != ET_DYN) {
        g_elf_err = "not ET_EXEC or ET_DYN";
        return -1;
    }
    if (eh.e_phnum == 0u || eh.e_phnum > ELF_MAX_PHDRS) {
        g_elf_err = "e_phnum out of range";
        return -1;
    }
    if (eh.e_phoff + (uint64_t)eh.e_phnum * sizeof(elf64_phdr_t) > node->size) {
        g_elf_err = "program header table outside the file";
        return -1;
    }
    if (eh.e_type == ET_DYN) {
        if ((base_hint & 0xFFFull) != 0u || base_hint < VMM_USER_BASE ||
            base_hint >= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
            g_elf_err = "ET_DYN base outside the user arena";
            return -1;
        }
        bias = base_hint;
    }
    if (bias + eh.e_entry >= VMM_USER_BASE + VMM_USER_ARENA_SPAN) {
        g_elf_err = "entry point outside the user arena";
        return -1;
    }

    vmm_set_file_reader(elf_node_read_page);

    img->entry = bias + eh.e_entry;
    img->main_entry = img->entry;
    /* [N6 b59] 一行坐标：偏了 0x1000 的话，`chrome+0x...` 和 objdump 的地址就会差一页，
     * 之前几批就是拿这种偏移去反汇编，看到的字节和现场对不上。 */
    sh_print(SH_PLAIN, "[n6] node bias=");
    show_hex(bias);
    sh_print(SH_PLAIN, " entry=");
    show_hex(img->entry);
    sh_newline();
    img->segments = 0u;
    img->pages = 0u;
    img->file_bytes = node->size;
    img->load_base = 0u;
    img->has_interp = 0u;
    img->interp[0] = '\0';
    /* auxv 要用的三项：AT_PHDR 必须是映射后的虚拟地址，不是文件偏移。 */
    img->phdr = bias + eh.e_phoff;
    img->phent = (uint32_t)sizeof(elf64_phdr_t);
    img->phnum = (uint32_t)eh.e_phnum;

    for (i = 0u; i < (uint32_t)eh.e_phnum; ++i) {
        uint64_t poff = eh.e_phoff + (uint64_t)i * (uint64_t)sizeof(elf64_phdr_t);

        if (ramfs_node_read_at(node, poff, (uint8_t *)(void *)&ph, sizeof(ph), &got) !=
                RAMFS_OK || got < (uint64_t)sizeof(ph)) {
            g_elf_err = "cannot read a program header";
            return -1;
        }
        if (ph.p_type == PT_INTERP) {
            /* 只要路径，不读内容：ld.so 由调用方（task 层）单独装。 */
            uint32_t k = 0u;
            uint8_t c = 0u;
            while (k + 1u < (uint32_t)sizeof(img->interp) &&
                   ph.p_offset + (uint64_t)k < node->size) {
                if (ramfs_node_read_at(node, ph.p_offset + (uint64_t)k, &c, 1u, &got) !=
                    RAMFS_OK || got != 1u) {
                    break;
                }
                if (c == 0u) {
                    break;
                }
                img->interp[k] = (char)c;
                ++k;
            }
            img->interp[k] = '\0';
            img->has_interp = (k != 0u) ? 1u : 0u;
            continue;
        }
        if (ph.p_type != PT_LOAD || ph.p_memsz == 0u) {
            continue;
        }
        {
            uint64_t page_off = ph.p_vaddr & 0xFFFull;
            uint64_t va = bias + (ph.p_vaddr - page_off);
            uint64_t len = (page_off + ph.p_memsz + 0xFFFull) & ~0xFFFull;
            uint64_t file_off = ph.p_offset - page_off;
            int writable = (ph.p_flags & 0x2u) ? 1 : 0;

            if (img->load_base == 0u) {
                img->load_base = va;
            }
            /* [N7] chrome 走的就是这条路径：把每个 PT_LOAD 登记进模块表，
             * 崩溃行才能显示 `chrome-headless-shell+0x...` 而不是 `mod=?`。 */
            lx_mod_add(node->name, va, len, file_off,
                       (ph.p_vaddr >= ph.p_offset) ? (ph.p_vaddr - ph.p_offset) : 0u);
            if (vmm_file_map(space, va, len, (void *)node, file_off, writable) != 0) {
                g_elf_err = "vmm_file_map failed (file VMA table full?)";
                return -1;
            }
            img->segments += 1u;
            img->pages += (uint32_t)(len / VMM_PAGE_SIZE);
        }
    }

    g_elf_err = "ok";
    return 0;
}
