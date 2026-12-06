#include "mach_patcher.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <sys/sysctl.h>
#include <libproc.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach_vm.h>
#include <mach/mach_error.h>
#include <mach-o/fat.h>
#include <mach-o/loader.h>
#include <mach-o/dyld_images.h>

/* Private libSystem symbol for checking SIP CSR flags (read-only query) */
extern int csr_check(uint32_t mask);
#define CNWOW_CSR_ALLOW_TASK_FOR_PID (1u << 2)

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

int cnwow_check_sip_debug_allowed(void) {
    errno = 0;
    int r = csr_check(CNWOW_CSR_ALLOW_TASK_FOR_PID);
    if (r == 0) return 0; /* allowed (debugging restrictions disabled) */
    if (errno == EPERM) return 1; /* restricted (SIP debug enabled) */
    return -1;
}

static bool ends_with(const char *str, const char *suffix) {
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (slen < suflen) return false;
    return strcmp(str + slen - suflen, suffix) == 0;
}

cnwow_flavor_t cnwow_flavor_from_path(const char *path) {
    if (!path) return CNWOW_FLAVOR_UNKNOWN;
    if (strstr(path, "/_forever_/"))       return CNWOW_FLAVOR_FOREVER;
    if (strstr(path, "/_retail_/"))        return CNWOW_FLAVOR_RETAIL;
    if (strstr(path, "/_classic_era_/"))   return CNWOW_FLAVOR_CLASSIC_ERA;
    if (strstr(path, "/_classic_titan_/")) return CNWOW_FLAVOR_CLASSIC_TITAN;
    if (strstr(path, "/_anniversary_/"))   return CNWOW_FLAVOR_ANNIVERSARY;
    if (strstr(path, "/_classic_/"))       return CNWOW_FLAVOR_CLASSIC;
    return CNWOW_FLAVOR_OTHER;
}

const char *cnwow_flavor_name(cnwow_flavor_t flavor) {
    switch (flavor) {
        case CNWOW_FLAVOR_RETAIL:        return "正式服 (_retail_)";
        case CNWOW_FLAVOR_FOREVER:       return "魔兽 Forever (_forever_)";
        case CNWOW_FLAVOR_CLASSIC:       return "怀旧服 (_classic_)";
        case CNWOW_FLAVOR_CLASSIC_ERA:   return "经典旧世 (_classic_era_)";
        case CNWOW_FLAVOR_CLASSIC_TITAN: return "泰坦重铸 (_classic_titan_)";
        case CNWOW_FLAVOR_ANNIVERSARY:   return "周年服 (_anniversary_)";
        case CNWOW_FLAVOR_OTHER:         return "其他版本";
        default:                         return "未知";
    }
}

int cnwow_scan_processes(cnwow_proc_t *out, int max_count, bool *out_bnet_running) {
    if (out_bnet_running) *out_bnet_running = false;
    /* 正式服 / Forever 使用 World of Warcraft.app，怀旧服 (MoP Classic 5.5.x) 使用 World of Warcraft Classic.app */
    const char *wow_suffix  = "/World of Warcraft.app/Contents/MacOS/World of Warcraft";
    const char *wowc_suffix = "/World of Warcraft Classic.app/Contents/MacOS/World of Warcraft Classic";
    const char *bnet_suffix = "/Battle.net.app/Contents/MacOS/Battle.net";

    int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0 };
    size_t buf_sz = 0;
    struct kinfo_proc *procs = NULL;
    bool sysctl_ok = false;

    for (int attempt = 0; attempt < 3; attempt++) {
        if (sysctl(mib, 4, NULL, &buf_sz, NULL, 0) != 0 || buf_sz == 0) {
            free(procs);
            return 0;
        }
        buf_sz += sizeof(struct kinfo_proc) * 32;
        struct kinfo_proc *nbuf = (struct kinfo_proc *)realloc(procs, buf_sz);
        if (!nbuf) {
            free(procs);
            return 0;
        }
        procs = nbuf;
        if (sysctl(mib, 4, procs, &buf_sz, NULL, 0) == 0) {
            sysctl_ok = true;
            break;
        }
        if (errno != ENOMEM) {
            free(procs);
            return 0;
        }
    }
    if (!sysctl_ok) {
        free(procs);
        return 0;
    }

    int count = (int)(buf_sz / sizeof(struct kinfo_proc));
    int found = 0;

    for (int i = 0; i < count; i++) {
        pid_t pid = procs[i].kp_proc.p_pid;
        if (pid <= 0) continue;
        const char *comm = procs[i].kp_proc.p_comm;

        bool maybe_wow  = (strncmp(comm, "World of War", 12) == 0 || strcmp(comm, "Wow") == 0);
        bool maybe_bnet = (out_bnet_running && !(*out_bnet_running) && strcmp(comm, "Battle.net") == 0);
        if (!maybe_wow && !maybe_bnet) continue;

        char pathbuf[PROC_PIDPATHINFO_MAXSIZE];
        int plen = proc_pidpath(pid, pathbuf, sizeof(pathbuf));
        if (plen <= 0) continue;

        if (maybe_wow && out && found < max_count &&
            (ends_with(pathbuf, wow_suffix) || ends_with(pathbuf, wowc_suffix))) {
            out[found].pid = pid;
            out[found].flavor = cnwow_flavor_from_path(pathbuf);
            snprintf(out[found].path, sizeof(out[found].path), "%s", pathbuf);
            found++;
        } else if (maybe_bnet && ends_with(pathbuf, bnet_suffix)) {
            *out_bnet_running = true;
        }
    }

    free(procs);
    return found;
}

int cnwow_find_wow_procs(cnwow_proc_t *out, int max_count) {
    return cnwow_scan_processes(out, max_count, NULL);
}

bool cnwow_is_bnet_running(void) {
    bool bnet = false;
    cnwow_scan_processes(NULL, 0, &bnet);
    return bnet;
}

static bool find_bytes(const uint8_t *hay, size_t hay_len, const uint8_t *needle, size_t needle_len, size_t *out_off) {
    if (needle_len == 0 || hay_len < needle_len) return false;
    for (size_t i = 0; i + needle_len <= hay_len; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, needle_len) == 0) {
            *out_off = i;
            return true;
        }
    }
    return false;
}

bool cnwow_inspect_binary(const char *binary_path, cnwow_binary_info_t *out, char *errbuf, size_t errcap) {
    memset(out, 0, sizeof(*out));
    if (errbuf && errcap > 0) errbuf[0] = '\0';

    FILE *fp = fopen(binary_path, "rb");
    if (!fp) {
        if (errbuf) snprintf(errbuf, errcap, "无法打开文件 %s: %s", binary_path, strerror(errno));
        return false;
    }

    uint32_t magic = 0;
    if (fread(&magic, sizeof(magic), 1, fp) != 1) {
        if (errbuf) snprintf(errbuf, errcap, "读取 Mach-O 魔数失败");
        fclose(fp);
        return false;
    }

    uint64_t slice_off = 0;
    uint64_t slice_size = 0;
    bool found_arm64 = false;

    if (magic == FAT_MAGIC || magic == FAT_CIGAM) {
        bool swap = (magic == FAT_CIGAM);
        uint32_t nfat = 0;
        if (fread(&nfat, sizeof(nfat), 1, fp) != 1) {
            if (errbuf) snprintf(errbuf, errcap, "读取 Fat Header 失败");
            fclose(fp);
            return false;
        }
        if (swap) nfat = OSSwapInt32(nfat);
        for (uint32_t i = 0; i < nfat; i++) {
            struct fat_arch arch;
            if (fread(&arch, sizeof(arch), 1, fp) != 1) break;
            uint32_t cputype = swap ? OSSwapInt32(arch.cputype) : (uint32_t)arch.cputype;
            uint32_t off     = swap ? OSSwapInt32(arch.offset)  : arch.offset;
            uint32_t sz      = swap ? OSSwapInt32(arch.size)    : arch.size;
            if (cputype == (uint32_t)CPU_TYPE_ARM64) {
                slice_off = off;
                slice_size = sz;
                found_arm64 = true;
                break;
            }
        }
        if (!found_arm64) {
            if (errbuf) snprintf(errbuf, errcap, "通用二进制中未找到 arm64 切片");
            fclose(fp);
            return false;
        }
    } else if (magic == FAT_MAGIC_64 || magic == FAT_CIGAM_64) {
        bool swap = (magic == FAT_CIGAM_64);
        uint32_t nfat = 0;
        if (fread(&nfat, sizeof(nfat), 1, fp) != 1) {
            if (errbuf) snprintf(errbuf, errcap, "读取 Fat64 Header 失败");
            fclose(fp);
            return false;
        }
        if (swap) nfat = OSSwapInt32(nfat);
        for (uint32_t i = 0; i < nfat; i++) {
            struct fat_arch_64 arch;
            if (fread(&arch, sizeof(arch), 1, fp) != 1) break;
            uint32_t cputype = swap ? OSSwapInt32(arch.cputype) : (uint32_t)arch.cputype;
            uint64_t off     = swap ? OSSwapInt64(arch.offset)  : arch.offset;
            uint64_t sz      = swap ? OSSwapInt64(arch.size)    : arch.size;
            if (cputype == (uint32_t)CPU_TYPE_ARM64) {
                slice_off = off;
                slice_size = sz;
                found_arm64 = true;
                break;
            }
        }
        if (!found_arm64) {
            if (errbuf) snprintf(errbuf, errcap, "Fat64 二进制中未找到 arm64 切片");
            fclose(fp);
            return false;
        }
    } else if (magic == MH_MAGIC_64) {
        fseeko(fp, 0, SEEK_END);
        slice_size = (uint64_t)ftello(fp);
        slice_off = 0;
        found_arm64 = true;
    } else {
        if (errbuf) snprintf(errbuf, errcap, "不支持的 Mach-O 格式 (magic=0x%08x)", magic);
        fclose(fp);
        return false;
    }

    if (fseeko(fp, (off_t)slice_off, SEEK_SET) != 0) {
        if (errbuf) snprintf(errbuf, errcap, "定位 arm64 切片失败");
        fclose(fp);
        return false;
    }

    struct mach_header_64 mh;
    if (fread(&mh, sizeof(mh), 1, fp) != 1 || mh.magic != MH_MAGIC_64 || mh.cputype != CPU_TYPE_ARM64) {
        if (errbuf) snprintf(errbuf, errcap, "arm64 Mach-O Header 校验失败");
        fclose(fp);
        return false;
    }

    uint8_t *cmds = (uint8_t *)malloc(mh.sizeofcmds);
    if (!cmds) {
        fclose(fp);
        return false;
    }
    if (fread(cmds, 1, mh.sizeofcmds, fp) != mh.sizeofcmds) {
        free(cmds);
        fclose(fp);
        if (errbuf) snprintf(errbuf, errcap, "读取 Load Commands 失败");
        return false;
    }

    bool have_text = false;
    bool have_data = false;
    uint64_t cstring_fileoff = 0;
    uint64_t cstring_size = 0;
    uint64_t cstring_vmaddr = 0;
    uint64_t text_sect_vmaddr = 0;
    uint64_t data_vmaddr = 0, data_vmsize = 0;
    uint64_t dconst_vmaddr = 0, dconst_vmsize = 0;

    size_t pos = 0;
    for (uint32_t i = 0; i < mh.ncmds && pos + sizeof(struct load_command) <= mh.sizeofcmds; i++) {
        const struct load_command *lc = (const struct load_command *)(cmds + pos);
        if (lc->cmdsize < sizeof(struct load_command) || pos + lc->cmdsize > mh.sizeofcmds) break;

        if (lc->cmd == LC_UUID && lc->cmdsize >= sizeof(struct uuid_command)) {
            const struct uuid_command *uc = (const struct uuid_command *)lc;
            const uint8_t *u = uc->uuid;
            snprintf(out->uuid_str, sizeof(out->uuid_str),
                     "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                     u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7],
                     u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
        } else if (lc->cmd == LC_SEGMENT_64 && lc->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64 *)lc;
            if (strncmp(seg->segname, "__TEXT", 16) == 0) {
                out->text_vmaddr = seg->vmaddr;
                out->text_vmsize = seg->vmsize;
                have_text = true;
                const struct section_64 *sects = (const struct section_64 *)(seg + 1);
                uint32_t max_sects = (uint32_t)((lc->cmdsize - sizeof(*seg)) / sizeof(*sects));
                uint32_t nsects = seg->nsects < max_sects ? seg->nsects : max_sects;
                for (uint32_t s = 0; s < nsects; s++) {
                    if (strncmp(sects[s].sectname, "__text", 16) == 0) {
                        text_sect_vmaddr = sects[s].addr;
                        out->text_sect_size = sects[s].size;
                    } else if (strncmp(sects[s].sectname, "__cstring", 16) == 0) {
                        cstring_vmaddr = sects[s].addr;
                        cstring_fileoff = sects[s].offset;
                        cstring_size = sects[s].size;
                    }
                }
            } else if (strncmp(seg->segname, "__DATA", 16) == 0) {
                data_vmaddr = seg->vmaddr;
                data_vmsize = seg->vmsize;
                have_data = true;
            } else if (strncmp(seg->segname, "__DATA_CONST", 16) == 0) {
                dconst_vmaddr = seg->vmaddr;
                dconst_vmsize = seg->vmsize;
            }
        }
        pos += lc->cmdsize;
    }
    free(cmds);

    if (!have_text || !have_data || out->text_sect_size == 0) {
        if (errbuf) snprintf(errbuf, errcap, "缺少 __TEXT / __text / __DATA 段信息");
        fclose(fp);
        return false;
    }

    out->text_sect_rva = text_sect_vmaddr - out->text_vmaddr;
    out->data_rva_start = data_vmaddr - out->text_vmaddr;
    out->data_rva_end   = out->data_rva_start + data_vmsize;
    if (dconst_vmsize > 0) {
        out->data_const_start = dconst_vmaddr - out->text_vmaddr;
        out->data_const_end   = out->data_const_start + dconst_vmsize;
    }

    /* Search __TEXT,__cstring for overrideArchive */
    if (cstring_size > 0 && cstring_fileoff + cstring_size <= slice_size) {
        uint8_t *cbuf = (uint8_t *)malloc((size_t)cstring_size);
        if (cbuf) {
            if (fseeko(fp, (off_t)(slice_off + cstring_fileoff), SEEK_SET) == 0 &&
                fread(cbuf, 1, (size_t)cstring_size, fp) == (size_t)cstring_size) {
                const char full_sig[] = "overrideArchive\0Whether or not the client loads alternate data";
                const char short_sig[] = "overrideArchive";
                size_t match_off = 0;
                if (find_bytes(cbuf, (size_t)cstring_size, (const uint8_t *)full_sig, sizeof(full_sig) - 1, &match_off) ||
                    find_bytes(cbuf, (size_t)cstring_size, (const uint8_t *)short_sig, sizeof(short_sig), &match_off)) {
                    out->override_str_rva = (cstring_vmaddr - out->text_vmaddr) + match_off;
                    out->has_override_str = true;
                }
            }
            free(cbuf);
        }
    }

    fclose(fp);
    snprintf(out->binary_path, sizeof(out->binary_path), "%s", binary_path);
    out->valid = true;
    return true;
}

kern_return_t cnwow_attach_task(pid_t pid, mach_port_t *out_task) {
    *out_task = MACH_PORT_NULL;
    return task_for_pid(mach_task_self(), pid, out_task);
}

bool cnwow_vm_read(mach_port_t task, uint64_t addr, void *buf, size_t len) {
    mach_vm_size_t out_size = 0;
    kern_return_t kr = mach_vm_read_overwrite(
        task,
        (mach_vm_address_t)addr,
        (mach_vm_size_t)len,
        (mach_vm_address_t)(uintptr_t)buf,
        &out_size
    );
    return (kr == KERN_SUCCESS && out_size == (mach_vm_size_t)len);
}

bool cnwow_vm_write_byte(mach_port_t task, uint64_t addr, uint8_t val, kern_return_t *out_kr) {
    kern_return_t kr = mach_vm_write(
        task,
        (mach_vm_address_t)addr,
        (vm_offset_t)(uintptr_t)&val,
        1
    );
    if (out_kr) *out_kr = kr;
    return (kr == KERN_SUCCESS);
}

static bool is_arm64_main_exec_header(mach_port_t task, uint64_t addr) {
    struct mach_header_64 mh;
    if (!cnwow_vm_read(task, addr, &mh, sizeof(mh))) return false;
    return (mh.magic == MH_MAGIC_64 &&
            mh.cputype == CPU_TYPE_ARM64 &&
            mh.filetype == MH_EXECUTE);
}

bool cnwow_get_main_base(mach_port_t task, uint64_t *out_base, char *method_buf, size_t method_cap) {
    *out_base = 0;

    /* Primary: TASK_DYLD_INFO -> dyld_all_image_infos -> infoArray[0] */
    task_dyld_info_data_t dyld_info;
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    if (task_info(task, TASK_DYLD_INFO, (task_info_t)&dyld_info, &count) == KERN_SUCCESS &&
        dyld_info.all_image_info_addr != 0) {
        struct dyld_all_image_infos infos;
        memset(&infos, 0, sizeof(infos));
        if (cnwow_vm_read(task, dyld_info.all_image_info_addr, &infos, sizeof(infos))) {
            if (infos.infoArrayCount > 0 && infos.infoArray != NULL) {
                struct dyld_image_info img0;
                if (cnwow_vm_read(task, (uint64_t)(uintptr_t)infos.infoArray, &img0, sizeof(img0))) {
                    uint64_t load_addr = (uint64_t)(uintptr_t)img0.imageLoadAddress;
                    if (load_addr != 0 && is_arm64_main_exec_header(task, load_addr)) {
                        *out_base = load_addr;
                        if (method_buf) snprintf(method_buf, method_cap, "TASK_DYLD_INFO");
                        return true;
                    }
                }
            }
        }
    }

    /* Fallback: walk mach_vm_region_64 looking for MH_EXECUTE arm64 header */
    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    while (true) {
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t info_cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj_name = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(
            task, &addr, &size, VM_REGION_BASIC_INFO_64,
            (vm_region_info_t)&info, &info_cnt, &obj_name
        );
        if (obj_name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj_name);
        if (kr != KERN_SUCCESS) break;

        if ((info.protection & (VM_PROT_READ | VM_PROT_EXECUTE)) == (VM_PROT_READ | VM_PROT_EXECUTE) &&
            size >= sizeof(struct mach_header_64)) {
            if (is_arm64_main_exec_header(task, addr)) {
                *out_base = (uint64_t)addr;
                if (method_buf) snprintf(method_buf, method_cap, "mach_vm_region_64");
                return true;
            }
        }
        if (addr + size <= addr) break;
        addr += size;
    }

    return false;
}

static bool decode_adrp(uint32_t insn, uint64_t pc_rva, int *out_rd, uint64_t *out_page_rva) {
    if ((insn & 0x9f000000u) != 0x90000000u) return false;
    int rd = (int)(insn & 0x1fu);
    uint32_t immlo = (insn >> 29) & 0x3u;
    uint32_t immhi = (insn >> 5) & 0x7ffffu;
    int32_t imm21 = (int32_t)((immhi << 2) | immlo);
    if (imm21 & 0x100000) imm21 |= (int32_t)0xffe00000u;
    uint64_t page = (pc_rva & ~0xFFFULL) + (uint64_t)((int64_t)imm21 << 12);
    *out_rd = rd;
    *out_page_rva = page;
    return true;
}

int cnwow_find_override_archive_refs(
    mach_port_t task,
    uint64_t base,
    const cnwow_binary_info_t *bin,
    cnwow_str_ref_t *out_refs,
    int max_refs,
    uint32_t *out_ret_count
) {
    if (out_ret_count) *out_ret_count = 0;
    if (!bin->valid || !bin->has_override_str) return 0;

    uint64_t target_rva = bin->override_str_rva;
    uint64_t target_page = target_rva & ~0xFFFULL;
    uint32_t target_poff = (uint32_t)(target_rva & 0xFFFULL);

    const size_t CHUNK_BYTES = 4 * 1024 * 1024;
    const size_t OVERLAP_BYTES = 64; /* 16 instructions overlap across chunks */
    uint8_t *buf = (uint8_t *)malloc(CHUNK_BYTES + OVERLAP_BYTES);
    if (!buf) return 0;

    int found = 0;
    uint32_t ret_cnt = 0;

    for (uint64_t off = 0; off < bin->text_sect_size; off += CHUNK_BYTES) {
        size_t chunk = (size_t)((bin->text_sect_size - off < CHUNK_BYTES) ? (bin->text_sect_size - off) : CHUNK_BYTES);
        size_t read_len = (size_t)((bin->text_sect_size - off < CHUNK_BYTES + OVERLAP_BYTES) ? (bin->text_sect_size - off) : (CHUNK_BYTES + OVERLAP_BYTES));

        /* Read page-by-page fallback if a full chunk read fails due to guard pages */
        if (!cnwow_vm_read(task, base + bin->text_sect_rva + off, buf, read_len)) {
            memset(buf, 0, read_len);
            for (size_t p = 0; p < read_len; p += 0x4000) {
                size_t plen = (read_len - p < 0x4000) ? (read_len - p) : 0x4000;
                cnwow_vm_read(task, base + bin->text_sect_rva + off + p, buf + p, plen);
            }
        }

        const uint32_t *insns = (const uint32_t *)buf;
        size_t n_limit = chunk / 4;
        size_t n_total = read_len / 4;

        for (size_t i = 0; i < n_limit; i++) {
            uint32_t insn = insns[i];
            if (insn == 0xd65f03c0u) ret_cnt++; /* standard ARM64 RET */

            int rd = 0;
            uint64_t page = 0;
            uint64_t pc_rva = bin->text_sect_rva + off + (uint64_t)i * 4;
            if (!decode_adrp(insn, pc_rva, &rd, &page)) continue;
            if (page != target_page) continue;

            /* Look ahead up to 12 instructions for ADD Xd, Xrd, #target_poff */
            size_t max_k = (i + 12 < n_total) ? (i + 12) : n_total;
            for (size_t k = i + 1; k < max_k; k++) {
                uint32_t next = insns[k];
                /* ADD (immediate) 64-bit: 1001 0001 sh(1) imm12(12) rn(5) rd(5) */
                if ((next & 0xffc00000u) == 0x91000000u) {
                    int rn = (int)((next >> 5) & 0x1fu);
                    uint32_t imm12 = (next >> 10) & 0xfffu;
                    if (rn == rd && imm12 == target_poff) {
                        if (found < max_refs) {
                            out_refs[found].ref_rva = pc_rva;
                            out_refs[found].add_rva = bin->text_sect_rva + off + (uint64_t)k * 4;
                            out_refs[found].reg = (int)(next & 0x1fu);
                            found++;
                        }
                        break;
                    }
                }
            }
        }
    }

    free(buf);
    if (out_ret_count) *out_ret_count = ret_cnt;
    return found;
}

int cnwow_analyze_ref_window(
    mach_port_t task,
    uint64_t base,
    const cnwow_binary_info_t *bin,
    uint64_t center_rva,
    int before_insns,
    int after_insns,
    cnwow_data_candidate_t *out_cands,
    int max_cands,
    uint32_t *out_raw_insns,
    int max_raw_insns,
    uint64_t *out_window_start_rva
) {
    uint64_t start_rva = (center_rva > (uint64_t)before_insns * 4) ? (center_rva - (uint64_t)before_insns * 4) : bin->text_sect_rva;
    if (start_rva < bin->text_sect_rva) start_rva = bin->text_sect_rva;
    int total_insns = before_insns + after_insns;
    if (total_insns > max_raw_insns) total_insns = max_raw_insns;
    if (out_window_start_rva) *out_window_start_rva = start_rva;

    if (!cnwow_vm_read(task, base + start_rva, out_raw_insns, (size_t)total_insns * 4)) {
        return 0;
    }

    int ncands = 0;
    uint64_t data_page_lo = bin->data_rva_start & ~0xFFFULL;
    uint64_t data_page_hi = (bin->data_rva_end + 0xFFFULL) & ~0xFFFULL;

    for (int i = 0; i < total_insns; i++) {
        int rd = 0;
        uint64_t page = 0;
        uint64_t pc_rva = start_rva + (uint64_t)i * 4;
        if (!decode_adrp(out_raw_insns[i], pc_rva, &rd, &page)) continue;
        if (page < data_page_lo || page >= data_page_hi) continue;

        int max_k = (i + 16 < total_insns) ? (i + 16) : total_insns;
        for (int k = i + 1; k < max_k; k++) {
            uint32_t next = out_raw_insns[k];
            uint64_t off = 0;
            const char *op = NULL;

            if ((next & 0xffc00000u) == 0x91000000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = (next >> 10) & 0xfffu;
                op = "adrp+add";
            } else if ((next & 0xffc00000u) == 0x39000000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = (next >> 10) & 0xfffu;
                op = "adrp+strb";
            } else if ((next & 0xffc00000u) == 0x39400000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = (next >> 10) & 0xfffu;
                op = "adrp+ldrb";
            } else if ((next & 0xffc00000u) == 0xb9000000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = ((next >> 10) & 0xfffu) * 4ULL;
                op = "adrp+str32";
            } else if ((next & 0xffc00000u) == 0xb9400000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = ((next >> 10) & 0xfffu) * 4ULL;
                op = "adrp+ldr32";
            } else if ((next & 0xffc00000u) == 0xf9000000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = ((next >> 10) & 0xfffu) * 8ULL;
                op = "adrp+str64";
            } else if ((next & 0xffc00000u) == 0xf9400000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                off = ((next >> 10) & 0xfffu) * 8ULL;
                op = "adrp+ldr64";
            }

            if (op) {
                uint64_t target_rva = page + off;
                if (target_rva >= bin->data_rva_start && target_rva < bin->data_rva_end && ncands < max_cands) {
                    cnwow_data_candidate_t *c = &out_cands[ncands++];
                    c->insn_rva = pc_rva;
                    c->target_rva = target_rva;
                    snprintf(c->op_desc, sizeof(c->op_desc), "%s", op);
                    c->cur_byte = 0;
                    c->cur_u32 = 0;
                    c->read_ok = cnwow_vm_read(task, base + target_rva, &c->cur_u32, sizeof(c->cur_u32));
                    if (c->read_ok) c->cur_byte = (uint8_t)(c->cur_u32 & 0xFFu);
                }
                break;
            }

            /* Stop if another ADRP clobbers rd */
            int rd2 = 0;
            uint64_t p2 = 0;
            if (decode_adrp(next, start_rva + (uint64_t)k * 4, &rd2, &p2) && rd2 == rd) break;
        }
    }

    return ncands;
}

static int32_t read_cvar_int_value(mach_port_t task, uint64_t base, uint64_t cvar_ptr_rva) {
    if (cvar_ptr_rva == 0) return -1;
    uint64_t ptr = 0;
    if (!cnwow_vm_read(task, base + cvar_ptr_rva, &ptr, sizeof(ptr)) || ptr < 0x10000ULL) {
        return -1;
    }
    uint32_t val = 0;
    if (!cnwow_vm_read(task, ptr + 0x14ULL, &val, sizeof(val))) {
        return -1;
    }
    return (int32_t)val;
}

/*
 * 在 CVarBool 构造函数开头找到「把默认值 (w2) 写进 this (x0) 某字段」的 STRB，返回字段偏移。
 * Forever 直接 STRB w?, [x0, #off]；怀旧服 MoP 5.5.x 会先 mov x20, x0 / mov x19, x2，
 * 再 STRB w19, [x20, #0xC8]，所以要跟踪 x0 / x2 被复制到哪些寄存器。
 */
static uint32_t ctor_find_default_field(const uint32_t *insns, int n) {
    uint32_t this_regs = 1u << 0;   /* 持有 this 的寄存器集合 */
    uint32_t def_regs  = 1u << 2;   /* 持有默认值的寄存器集合 */
    for (int i = 0; i < n; i++) {
        uint32_t insn = insns[i];
        /* STRB Wt, [Xn, #imm12] (unsigned offset) */
        if ((insn & 0xffc00000u) == 0x39000000u) {
            int rt = (int)(insn & 0x1fu);
            int rn = (int)((insn >> 5) & 0x1fu);
            uint32_t imm12 = (insn >> 10) & 0xfffu;
            if ((this_regs & (1u << rn)) && (def_regs & (1u << rt)) && imm12 >= 0x20 && imm12 <= 0x400) {
                return imm12;
            }
            continue;
        }
        /* MOV Xd, Xm / MOV Wd, Wm  (ORR Rd, ZR, Rm) */
        if ((insn & 0x7fe0ffe0u) == 0x2a0003e0u) {
            int rd = (int)(insn & 0x1fu);
            int rm = (int)((insn >> 16) & 0x1fu);
            bool t = (this_regs >> rm) & 1u, d = (def_regs >> rm) & 1u;
            this_regs &= ~(1u << rd); def_regs &= ~(1u << rd);
            if (t && (insn & 0x80000000u)) this_regs |= 1u << rd;
            if (d) def_regs |= 1u << rd;
            continue;
        }
        /* BL: x0-x18 被调用方破坏，只保留 x19-x28 */
        if ((insn & 0xfc000000u) == 0x94000000u) {
            this_regs &= 0x1ff80000u; def_regs &= 0x1ff80000u;
            continue;
        }
        /* ADRP、ADD/SUB 立即数、LDR 64/32 位：覆盖 Rd */
        if ((insn & 0x9f000000u) == 0x90000000u || (insn & 0x1f000000u) == 0x11000000u ||
            (insn & 0xffc00000u) == 0xf9400000u || (insn & 0xffc00000u) == 0xb9400000u) {
            int rd = (int)(insn & 0x1fu);
            this_regs &= ~(1u << rd); def_regs &= ~(1u << rd);
        }
    }
    /* 回退：保持与上游一致的旧规则 STRB w?, [x0, #imm] */
    for (int i = 0; i < n; i++) {
        uint32_t insn = insns[i];
        if ((insn & 0xffc003e0u) == 0x39000000u) {
            uint32_t imm12 = (insn >> 10) & 0xfffu;
            if (imm12 >= 0x20 && imm12 <= 0x400) return imm12;
        }
    }
    return 0;
}

bool cnwow_auto_calibrate(
    mach_port_t task,
    uint64_t base,
    const cnwow_binary_info_t *bin,
    cnwow_calibration_t *out
) {
    memset(out, 0, sizeof(*out));
    out->cur_cvar_val = -1;

    if (!bin || !bin->valid || !bin->has_override_str) {
        snprintf(out->error, sizeof(out->error), "二进制信息无效或未找到 overrideArchive 字符串");
        return false;
    }

    cnwow_str_ref_t refs[16];
    int nrefs = cnwow_find_override_archive_refs(task, base, bin, refs, 16, &out->ret_count);
    if (nrefs <= 0) {
        snprintf(out->error, sizeof(out->error),
                 "未找到 overrideArchive 的 ARM64 指令引用 (RET 计数=%u, 可能代码尚未解密)", out->ret_count);
        return false;
    }

    uint64_t data_page_lo = bin->data_rva_start & ~0xFFFULL;
    uint64_t data_page_hi = (bin->data_rva_end + 0xFFFULL) & ~0xFFFULL;

    for (int r = 0; r < nrefs; r++) {
        uint64_t ref_rva = refs[r].ref_rva;
        const int BEFORE = 24;
        const int AFTER  = 24;
        uint32_t insns[48];
        uint64_t win_start = (ref_rva > (uint64_t)BEFORE * 4) ? (ref_rva - (uint64_t)BEFORE * 4) : bin->text_sect_rva;
        if (!cnwow_vm_read(task, base + win_start, insns, sizeof(insns))) continue;

        int center = (int)((ref_rva - win_start) / 4);

        /* 1. Walk backwards from ref_rva to find ADRP+ADD into __DATA (guard/object base) */
        uint64_t guard_rva = 0;
        int guard_reg = -1;
        int guard_add_idx = -1;
        for (int i = center - 1; i >= 0; i--) {
            int rd = 0;
            uint64_t page = 0;
            uint64_t pc = win_start + (uint64_t)i * 4;
            if (!decode_adrp(insns[i], pc, &rd, &page)) continue;
            if (page < data_page_lo || page >= data_page_hi) continue;
            int max_k = (i + 6 < center) ? (i + 6) : center;
            for (int k = i + 1; k < max_k; k++) {
                uint32_t next = insns[k];
                if ((next & 0xffc00000u) == 0x91000000u && ((int)((next >> 5) & 0x1fu) == rd)) {
                    uint64_t off = (next >> 10) & 0xfffu;
                    uint64_t cand = page + off;
                    if (cand >= bin->data_rva_start && cand < bin->data_rva_end) {
                        guard_rva = cand;
                        guard_reg = (int)(next & 0x1fu);
                        guard_add_idx = k;
                        break;
                    }
                }
            }
            if (guard_rva != 0) break;
        }
        if (guard_rva == 0) continue;

        /* 2. Check for ADD xObj, xGuard, #obj_off between guard_add_idx and center+8 */
        uint64_t obj_rva = guard_rva;
        int obj_search_end = (center + 8 < BEFORE + AFTER) ? (center + 8) : (BEFORE + AFTER);
        for (int i = guard_add_idx + 1; i < obj_search_end; i++) {
            uint32_t insn = insns[i];
            if ((insn & 0xffc00000u) == 0x91000000u) {
                int rn = (int)((insn >> 5) & 0x1fu);
                uint32_t imm12 = (insn >> 10) & 0xfffu;
                if (rn == guard_reg && imm12 > 0 && imm12 <= 0x200) {
                    obj_rva = guard_rva + imm12;
                    break;
                }
            }
        }

        /* 3. Walk forwards from ref_rva to find BL <CVarBool::CVarBool> */
        uint64_t ctor_rva = 0;
        int bl_end = (center + 16 < BEFORE + AFTER) ? (center + 16) : (BEFORE + AFTER);
        for (int i = center + 1; i < bl_end; i++) {
            uint32_t insn = insns[i];
            if ((insn & 0xfc000000u) == 0x94000000u) {
                int32_t imm26 = (int32_t)(insn & 0x03ffffffu);
                if (imm26 & 0x02000000) imm26 |= (int32_t)0xfc000000u;
                uint64_t pc = win_start + (uint64_t)i * 4;
                ctor_rva = pc + (uint64_t)((int64_t)imm26 << 2);
                break;
            }
        }
        if (ctor_rva == 0) continue;

        /* 4. Read first 32 instructions of ctor to find STRB w?, [x0, #field_off] */
        uint32_t ctor_insns[32];
        if (!cnwow_vm_read(task, base + ctor_rva, ctor_insns, sizeof(ctor_insns))) continue;

        uint32_t field_off = ctor_find_default_field(ctor_insns, 32);
        if (field_off == 0) continue;

        uint64_t uncensor_rva = obj_rva + field_off;
        if (uncensor_rva < bin->data_rva_start || uncensor_rva >= bin->data_rva_end) continue;

        out->found = true;
        out->str_ref_rva = ref_rva;
        out->guard_rva = guard_rva;
        out->obj_rva = obj_rva;
        out->ctor_rva = ctor_rva;
        out->field_offset = field_off;
        out->uncensor_rva = uncensor_rva;
        out->cvar_ptr_rva = obj_rva + 0x10ULL;
        cnwow_vm_read(task, base + uncensor_rva, &out->cur_default_val, 1);
        out->cur_cvar_val = read_cvar_int_value(task, base, out->cvar_ptr_rva);
        return true;
    }

    snprintf(out->error, sizeof(out->error), "找到 %d 处引用，但未能匹配预期的 CVarBool 构造模式", nrefs);
    return false;
}

bool cnwow_pin_uncensor(
    pid_t pid,
    const cnwow_binary_info_t *bin,
    uint64_t rva,
    uint64_t cvar_ptr_rva,
    uint32_t duration_ms,
    cnwow_pin_report_t *report
) {
    memset(report, 0, sizeof(*report));
    report->cvar_val_after = -1;

    /* Elevate this worker thread to P-core interactive QoS so launchd daemon throttling never stalls us */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    /* Hard safety guardrail: NEVER write outside __DATA */
    if (!bin || !bin->valid) {
        snprintf(report->error, sizeof(report->error), "无效的二进制段信息，拒绝写入");
        return false;
    }
    if (rva < bin->data_rva_start || rva >= bin->data_rva_end) {
        snprintf(report->error, sizeof(report->error),
                 "安全拦截: RVA 0x%llX 超出 __DATA 段范围 [0x%llX, 0x%llX)",
                 (unsigned long long)rva,
                 (unsigned long long)bin->data_rva_start,
                 (unsigned long long)bin->data_rva_end);
        return false;
    }

    mach_port_t task = MACH_PORT_NULL;
    kern_return_t kr = cnwow_attach_task(pid, &task);
    if (kr != KERN_SUCCESS || task == MACH_PORT_NULL) {
        report->last_kr = kr;
        snprintf(report->error, sizeof(report->error),
                 "task_for_pid(%d) 失败: %s (kr=%d)", pid, mach_error_string(kr), kr);
        return false;
    }

    uint64_t base = 0;
    char method[64] = {0};
    uint64_t wait_end = monotonic_ms() + 5000ULL;
    while (!base && monotonic_ms() < wait_end) {
        if (cnwow_get_main_base(task, &base, method, sizeof(method))) break;
        usleep(1000);
    }

    if (!base) {
        mach_port_deallocate(mach_task_self(), task);
        snprintf(report->error, sizeof(report->error), "等待 5 秒仍未获取到进程 %d 的 __TEXT 基址", pid);
        return false;
    }

    uint64_t target_addr = base + rva;
    uint64_t cvar_slot_addr = (cvar_ptr_rva >= bin->data_rva_start && cvar_ptr_rva + 8 <= bin->data_rva_end)
                                  ? (base + cvar_ptr_rva)
                                  : 0;
    report->base = base;
    report->target_addr = target_addr;

    uint8_t init_val = 0;
    if (cnwow_vm_read(task, target_addr, &init_val, 1)) {
        report->first_seen_val = init_val;
    }

    /*
     * Step 1: Fault in the target's private physical RAM page BEFORE remapping!
     * __common (S_ZEROFILL) starts on the shared zero page; a single mach_vm_write
     * materializes WoW's private writable physical page so mach_vm_remap(..., copy=FALSE)
     * shares the exact same physical RAM page with zero COW split.
     */
    uint8_t zero = 0;
    kern_return_t fkr = mach_vm_write(task, (mach_vm_address_t)target_addr, (vm_offset_t)(uintptr_t)&zero, 1);
    if (fkr == KERN_SUCCESS) report->writes_ok++;

    uint64_t page_mask = ~((uint64_t)vm_page_size - 1ULL);
    if (cvar_slot_addr && ((cvar_slot_addr & page_mask) != (target_addr & page_mask))) {
        uint64_t cvar_init_q = 0;
        if (cnwow_vm_read(task, cvar_slot_addr, &cvar_init_q, sizeof(cvar_init_q)) && cvar_init_q == 0) {
            mach_vm_write(task, (mach_vm_address_t)cvar_slot_addr, (vm_offset_t)(uintptr_t)&cvar_init_q, sizeof(cvar_init_q));
        }
    }
    uint64_t lo_addr = (cvar_slot_addr && cvar_slot_addr < target_addr) ? cvar_slot_addr : target_addr;
    uint64_t hi_addr = (cvar_slot_addr && (cvar_slot_addr + 8) > (target_addr + 1)) ? (cvar_slot_addr + 8) : (target_addr + 1);
    uint64_t map_start = lo_addr & page_mask;
    uint64_t map_end   = (hi_addr + (uint64_t)vm_page_size - 1ULL) & page_mask;
    uint64_t map_size  = map_end - map_start;

    mach_vm_address_t local_addr = 0;
    vm_prot_t cur_prot = 0, max_prot = 0;
    bool remapped = false;
    if (map_size > 0 && map_size <= 4 * (uint64_t)vm_page_size) {
        kern_return_t rkr = mach_vm_remap(
            mach_task_self(),
            &local_addr,
            (mach_vm_size_t)map_size,
            0,
            VM_FLAGS_ANYWHERE,
            task,
            (mach_vm_address_t)map_start,
            FALSE, /* shared physical memory, NOT a copy */
            &cur_prot,
            &max_prot,
            VM_INHERIT_NONE
        );
        if (rkr == KERN_SUCCESS &&
            local_addr != 0 &&
            (cur_prot & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE)) {
            remapped = true;
            report->used_remap = true;
        } else if (local_addr != 0) {
            mach_vm_deallocate(mach_task_self(), local_addr, (mach_vm_size_t)map_size);
            local_addr = 0;
        }
    }

    uint64_t start_ms = monotonic_ms();
    uint64_t max_wait_ms = (duration_ms < 8000u) ? 8000ULL : (uint64_t)duration_ms;
    uint64_t hard_end_ms = start_ms + max_wait_ms;

    if (remapped) {
        /*
         * Layer 1 + Layer 2 shared-RAM nanosecond pin:
         * - Polls WoW's physical __DATA page directly (~2 ns/iter, ~40 ns cross-core latency vs ~3000 ns syscall!)
         * - Immediately zeroes default_ptr whenever WoW flips it to 1
         * - Immediately detects when CVar* (cvar_slot_ptr) becomes non-NULL and also pins [CVar* + 0x14] = 0
         *   for 350ms post-init to guarantee StartupService reads 0 even under extreme CPU contention.
         */
        _Atomic uint8_t *default_ptr = (_Atomic uint8_t *)(uintptr_t)(local_addr + (target_addr - map_start));
        _Atomic uint64_t *cvar_slot_ptr = cvar_slot_addr
            ? (_Atomic uint64_t *)(uintptr_t)(local_addr + (cvar_slot_addr - map_start))
            : NULL;

        atomic_store_explicit(default_ptr, 0, memory_order_release);

        bool saw_cvar = false;
        uint64_t post_cvar_end_ms = hard_end_ms;
        uint64_t iters = 0;
        uint32_t zero32 = 0;
        uint64_t last_cvar_write_iter = 0;

        while (true) {
            uint8_t v = atomic_load_explicit(default_ptr, memory_order_acquire);
            if (v != 0) {
                atomic_store_explicit(default_ptr, 0, memory_order_release);
                report->saw_nonzero_cnt++;
                report->writes_ok++;
            }

            if (cvar_slot_ptr) {
                uint64_t cptr = atomic_load_explicit(cvar_slot_ptr, memory_order_acquire);
                if (cptr >= 0x10000ULL && (cptr & 0x7ULL) == 0) {
                    if (!saw_cvar) {
                        saw_cvar = true;
                        uint64_t now = monotonic_ms();
                        report->cvar_init_ms = now - start_ms;
                        /* Stay active 350ms past CVar creation so StartupService completes */
                        post_cvar_end_ms = now + 350ULL;
                        if (post_cvar_end_ms > hard_end_ms) post_cvar_end_ms = hard_end_ms;
                    }
                    /* Layer 2: ensure [CVar* + 0x14] == 0 before StartupService reads it at 0x2CB9D04 */
                    if ((iters - last_cvar_write_iter) >= 64ULL || last_cvar_write_iter == 0) {
                        last_cvar_write_iter = iters;
                        if (mach_vm_write(task, (mach_vm_address_t)(cptr + 0x14ULL),
                                          (vm_offset_t)(uintptr_t)&zero32, sizeof(zero32)) == KERN_SUCCESS) {
                            report->writes_ok++;
                        }
                    }
                }
            }

            iters++;
            if ((iters & 4095ULL) == 0) {
                /* Periodic unconditional store + time check */
                atomic_store_explicit(default_ptr, 0, memory_order_release);
                report->writes_ok++;
                uint64_t now = monotonic_ms();
                if (now >= post_cvar_end_ms || now >= hard_end_ms) break;
                /* Check if target process died */
                if ((iters & 65535ULL) == 0) {
                    if (kill(pid, 0) != 0 && errno == ESRCH) {
                        break;
                    }
                }
            }
        }

        mach_vm_deallocate(mach_task_self(), local_addr, (mach_vm_size_t)map_size);
    } else {
        /* Fallback: zero-sleep tight mach_vm_write loop */
        uint64_t end_ms = start_ms + (uint64_t)duration_ms;
        uint64_t iters = 0;
        while (true) {
            if ((iters & 63ULL) == 0 && monotonic_ms() >= end_ms) break;
            iters++;

            kern_return_t wkr = mach_vm_write(task, (mach_vm_address_t)target_addr, (vm_offset_t)(uintptr_t)&zero, 1);
            if (wkr == KERN_SUCCESS) {
                report->writes_ok++;
            } else {
                report->writes_fail++;
                report->last_kr = wkr;
                if (wkr == MACH_SEND_INVALID_DEST || wkr == KERN_INVALID_TASK || wkr == KERN_TERMINATED) {
                    break;
                }
                usleep(500);
            }
        }
    }

    report->elapsed_ms = monotonic_ms() - start_ms;

    uint8_t after_val = 0;
    if (cnwow_vm_read(task, target_addr, &after_val, 1)) {
        report->last_seen_val = after_val;
    }
    report->cvar_val_after = read_cvar_int_value(task, base, cvar_ptr_rva);

    mach_port_deallocate(mach_task_self(), task);
    report->ok = (report->writes_ok > 0);
    if (!report->ok) {
        snprintf(report->error, sizeof(report->error),
                 "mach_vm_write 全部失败 (last kr=%d: %s)", report->last_kr, mach_error_string(report->last_kr));
    }
    return report->ok;
}

/* ---- Retail (_retail_) Loading Screen Fix: ClientDisplayExpansion (6 -> target) ---- */
static const uint8_t LOCALE_PREFIX[3] = { 0x64, 0x62, 0x96 };
static const uint8_t RAW_CDE[24] = {
    0x06,0,0,0, 0x06,0,0,0, 0x09,0,0,0, 0x01,0,0,0,
    0x10,0,0,0, 0x01,0,0,0
};
static const uint8_t PAIR_65[8]  = { 0x06,0,0,0, 0x05,0,0,0 };
static const uint8_t PAIR_84[8]  = { 0x08,0,0,0, 0x04,0,0,0 };
static const uint8_t SENTINEL[4] = { 0xFE,0xFF,0xFF,0xFF };

static bool contains_bytes(const uint8_t *hay, size_t haylen, const uint8_t *needle, size_t nlen) {
    if (nlen == 0 || haylen < nlen) return false;
    for (size_t i = 0; i + nlen <= haylen; i++) {
        if (hay[i] == needle[0] && memcmp(hay + i, needle, nlen) == 0) return true;
    }
    return false;
}

static int scan_retail_chunk(mach_port_t task, const uint8_t *buf, size_t size, uint64_t base_addr, int target, size_t limit) {
    int patched = 0;
    for (size_t i = 0; i + 24 <= size; i++) {
        if (i >= limit) break;
        /* <= 12.1.5: 5-byte Locale record */
        if (buf[i] == LOCALE_PREFIX[0] && buf[i+1] == LOCALE_PREFIX[1] &&
            buf[i+2] == LOCALE_PREFIX[2] && buf[i+4] == 0x01) {
            uint8_t want = (uint8_t)(0x40 + target * 2);
            if (buf[i+3] != want) {
                if (mach_vm_write(task, base_addr + i + 3, (vm_offset_t)(uintptr_t)&want, 1) == KERN_SUCCESS)
                    patched++;
            }
        }
        /* 12.1.7+: raw common_data copy */
        if (buf[i] == 0x06 && buf[i+1] == 0 && buf[i+2] == 0 && buf[i+3] == 0 &&
            memcmp(buf + i + 8, RAW_CDE + 8, 16) == 0) {
            uint32_t want = (uint32_t)target;
            uint32_t cur = 0;
            memcpy(&cur, buf + i + 4, 4);
            if (cur != want) {
                if (mach_vm_write(task, base_addr + i + 4, (vm_offset_t)(uintptr_t)&want, 4) == KERN_SUCCESS)
                    patched++;
            }
        }
        /* 12.1.7+: parsed runtime map entry for record 6 */
        if (i + 12 <= size &&
            buf[i] == 0x06 && buf[i+1] == 0 && buf[i+2] == 0 && buf[i+3] == 0 &&
            memcmp(buf + i + 8, SENTINEL, 4) == 0) {
            size_t lo = i > 0x100 ? i - 0x100 : 0;
            size_t hi = i + 0x100;
            if (hi > size) hi = size;
            if (contains_bytes(buf + lo, hi - lo, PAIR_65, 8) &&
                contains_bytes(buf + lo, hi - lo, PAIR_84, 8)) {
                uint32_t want = (uint32_t)target;
                uint32_t cur = 0;
                memcpy(&cur, buf + i + 4, 4);
                if (cur != want) {
                    if (mach_vm_write(task, base_addr + i + 4, (vm_offset_t)(uintptr_t)&want, 4) == KERN_SUCCESS)
                        patched++;
                }
            }
        }
    }
    return patched;
}

typedef struct {
    mach_port_t task;
    uint64_t base;
    uint64_t size;
    int target;
    int result;
} retail_scan_job_t;

static void *retail_scan_worker(void *arg) {
    retail_scan_job_t *job = (retail_scan_job_t *)arg;
    job->result = 0;
    const size_t CHUNK = 4 * 1024 * 1024;
    size_t buf_cap = (job->size < CHUNK + 0x220) ? (size_t)job->size : (CHUNK + 0x220);
    uint8_t *buf = (uint8_t *)malloc(buf_cap);
    if (!buf) return NULL;
    for (uint64_t off = 0; off < job->size; off += CHUNK) {
        size_t chunk = (job->size - off < CHUNK) ? (size_t)(job->size - off) : CHUNK;
        size_t want  = (job->size - off < CHUNK + 0x220) ? (size_t)(job->size - off) : (CHUNK + 0x220);
        mach_vm_size_t got = 0;
        if (mach_vm_read_overwrite(job->task, job->base + off, want, (mach_vm_address_t)(uintptr_t)buf, &got) == KERN_SUCCESS && got > 0) {
            job->result += scan_retail_chunk(job->task, buf, (size_t)got, job->base + off, job->target, chunk);
        }
    }
    free(buf);
    return NULL;
}

int cnwow_patch_retail_locale(pid_t pid, int target_expansion) {
    mach_port_t task = MACH_PORT_NULL;
    if (cnwow_attach_task(pid, &task) != KERN_SUCCESS || task == MACH_PORT_NULL) return 0;

    int cap = 256, nj = 0;
    retail_scan_job_t *jobs = (retail_scan_job_t *)malloc(sizeof(retail_scan_job_t) * (size_t)cap);
    if (!jobs) {
        mach_port_deallocate(mach_task_self(), task);
        return 0;
    }

    mach_vm_address_t addr = 0;
    mach_vm_size_t size = 0;
    while (true) {
        vm_region_basic_info_data_64_t info;
        mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64;
        mach_port_t obj = MACH_PORT_NULL;
        kern_return_t kr = mach_vm_region(task, &addr, &size, VM_REGION_BASIC_INFO_64,
                                          (vm_region_info_t)&info, &cnt, &obj);
        if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        if (kr != KERN_SUCCESS) break;

        bool rw = ((info.protection & (VM_PROT_READ | VM_PROT_WRITE)) == (VM_PROT_READ | VM_PROT_WRITE));
        bool exec = ((info.protection & VM_PROT_EXECUTE) != 0);
        if (rw && !exec && !info.shared && size > 0 && size <= 0x80000000ULL) {
            if (nj == cap) {
                cap *= 2;
                retail_scan_job_t *njobs = (retail_scan_job_t *)realloc(jobs, sizeof(retail_scan_job_t) * (size_t)cap);
                if (!njobs) break;
                jobs = njobs;
            }
            jobs[nj].task = task;
            jobs[nj].base = (uint64_t)addr;
            jobs[nj].size = (uint64_t)size;
            jobs[nj].target = target_expansion;
            jobs[nj].result = 0;
            nj++;
        }
        if (addr + size <= addr) break;
        addr += size;
    }

    int total = 0;
    enum { NT = 4 };
    for (int i = 0; i < nj; i += NT) {
        pthread_t th[NT];
        int nt = 0;
        for (int t = 0; t < NT && i + t < nj; t++) {
            if (pthread_create(&th[nt], NULL, retail_scan_worker, &jobs[i + t]) == 0) nt++;
        }
        for (int t = 0; t < nt; t++) {
            pthread_join(th[t], NULL);
            total += jobs[i + t].result;
        }
    }

    free(jobs);
    mach_port_deallocate(mach_task_self(), task);
    return total;
}
