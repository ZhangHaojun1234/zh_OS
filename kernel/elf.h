/* elf.h - ELF64 装载的对外结构：程序头解析 + 装进进程地址空间 */

#ifndef ZH_OS_ELF_H
#define ZH_OS_ELF_H

#include <stdint.h>

#include "vmm.h"

/* [N6] 文件作用域前置声明。写成 struct ramfs_node * 而不先声明的话，
 * GCC 会把这个标签放进「函数原型作用域」，跟 ramfs.h 里的完整定义变成
 * 两个不同类型，后面一律报 conflicting types。 */
struct ramfs_node;

/*
 * M6 补的这一层。到 M5 为止，"用户程序"还是内核自己拼出来的字节：task.c 里的 emitter
 * 一条条写 BB、BF、B8、CD 80。跟 Linux 的差别不在指令对不对，而在于程序不是外部产物，
 * 没有编译、没有链接、没有文件格式，也没有装载过程。
 * M6 让用户程序用 gcc 编成标准 ELF64（ET_EXEC），内核只管三件事：校验 ELF 头（magic、
 * class、machine、type、程序头表布局）；按 PT_LOAD 逐段装入进程自己的地址空间（4KB 页，
 * 按需分配帧）；用 e_entry 当 rip 进 ring3。
 * 支持范围是最小集：ET_EXEC + ET_DYN(static PIE) + EM_X86_64 + PT_LOAD，
 * N4 只做内核能自己完成的 R_X86_64_RELATIVE 重定位；PT_INTERP/符号重定位留给 N4.2。
 */

#define ELF_MAX_PHDRS   16u

/* 一次装载的结果，用来打印和验收。 */
typedef struct {
    uint64_t entry;       /* e_entry */
    uint32_t segments;    /* 装了几个 PT_LOAD */
    uint32_t pages;       /* 一共映射了多少个 4KB 页 */
    uint32_t file_bytes;  /* p_filesz 之和 */
    uint32_t mem_bytes;   /* p_memsz 之和 */
    uint32_t has_bss;     /* 有 p_memsz > p_filesz 的段（即 .bss） */
    uint32_t demand_pages;/* [ADD] M16：纯 .bss 页里有多少页登记成"按需"（装载时没分配） */
    uint32_t is_pie;      /* [ADD] N4：ET_DYN，装载时加了 load_bias */
    uint32_t relocs;      /* [ADD] N4：内核实际处理的相对重定位条数 */
    uint32_t unsupported_relocs; /* [ADD] N4：需要 ld.so 的符号/PLT 重定位条数 */
    uint64_t load_bias;   /* [ADD] N4：ET_DYN 的装载偏移（ET_EXEC 为 0） */
    uint64_t phdr;        /* [ADD] N4.2a：AT_PHDR 的值 */
    uint32_t phent;       /* [ADD] N4.2a：AT_PHENT */
    uint32_t phnum;       /* [ADD] N4.2a：AT_PHNUM */
    uint32_t has_interp;  /* [ADD] N4.2a：存在 PT_INTERP */
    char interp[128];     /* [ADD] N4.2a：PT_INTERP 的路径（N4.2b 才装载） */
    uint64_t load_base;   /* [ADD] N4.2b：第一个 PT_LOAD 的装载基址 */
    uint64_t main_entry;  /* [ADD] N4.2b：主程序 e_entry（有 interpreter 时 boot 到 interp） */
    uint64_t interp_base; /* [ADD] N4.2b：interpreter 的装载基址（AT_BASE） */
    uint64_t interp_entry;/* [ADD] N4.2b：interpreter 的入口 */
} elf_image_t;

/*
 * 把 blob 里的 ELF 装进 space：逐段分配 4KB 帧、映射、拷贝，p_memsz 超出 p_filesz 的那部分
 * （.bss）清零。成功 0，失败 -1，原因见 elf_last_error()。
 */
int elf_load_into(vmm_space_t *space, const uint8_t *blob, uint64_t size,
                  elf_image_t *img);

/* [N4.2b2b2] 按指定 base 装载 ET_DYN；ET_EXEC 仍按文件里的绝对地址。
 * 用于把 main、ld.so、libc 分别装到不同地址，避免都挤在 0x40000000。 */
int elf_load_at(vmm_space_t *space, const uint8_t *blob, uint64_t size,
                uint64_t base_hint, int is_interp, elf_image_t *img);

/* [N6] 从 ramfs 节点按页装载：只登记文件 VMA，一个字节内容都不预读。
 * chrome-headless-shell 有 216MB，预拷贝装不下；缺页时由 vmm_file_fault
 * 通过 ramfs_node_read_at 现场从磁盘 pak 读那一页。
 * ET_DYN 用 base_hint，ET_EXEC 用文件里的绝对地址。成功 0，失败 -1。 */
int elf_load_node(vmm_space_t *space, struct ramfs_node *node, uint64_t base_hint,
                  elf_image_t *img);

/* 最近一次失败的原因（人类可读的一行）。 */
const char *elf_last_error(void);

/*
 * 只解析不装载：把 ELF 头和每个 PT_LOAD 的关键字段打到屏幕上。elf 命令用它证明内核
 * 真的在读这个文件格式。
 */
void elf_report(const uint8_t *blob, uint64_t size);

#endif /* ZH_OS_ELF_H */
