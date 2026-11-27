/* cmd_vmx.c - M47: `vmx` command (Intel VT-x probe).
 *
 * usage: vmx       read-only probe (CPUID + MSR, changes nothing)
 *        vmx on    really execute VMXON / VMXOFF after the probe
 *
 * MSR reads and VMXON go through fault-safe stubs, so environments that expose
 * the CPUID VMX bit but not the MSRs (VirtualBox nested VT-x, Hyper-V backend)
 * just print "#GP" instead of panicking the whole kernel.
 */

#include "cmd_vmx.h"

#include <stdint.h>

#include "../drivers/vmx.h"
#include "shell.h"

static void put_hex64(uint64_t v, enum sh_level lv)
{
    char b[20];
    int i;
    const char *hex = "0123456789abcdef";

    if (v == 0ull) {
        b[0] = '0';
        b[1] = '\0';
    } else {
        b[0] = '0';
        b[1] = 'x';
        for (i = 15; i >= 0; --i) {
            b[2 + (15 - i)] = hex[(uint32_t)(v >> (uint32_t)(i * 4)) & 0xFu];
        }
        b[18] = '\0';
    }
    sh_print(lv, b);
}

static void put_yes_no(int yes)
{
    if (yes) {
        sh_print(SH_OK, "yes");
    } else {
        sh_print(SH_WARN, "no");
    }
}

static void put_label(const char *s)
{
    sh_print(SH_PLAIN, s);
}

/* ok=0: reading this MSR raised #GP, i.e. the environment does not model it */
static void put_msr(uint64_t v, int ok)
{
    if (ok) {
        put_hex64(v, SH_INFO);
    } else {
        sh_print(SH_ERR, "#GP (MSR not implemented here)");
    }
}

int cmd_vmx(int argc, char **argv)
{
    vmx_info_t vi;
    int do_on = 0;

    if (argc >= 2 && argv[1][0] == 'o' && argv[1][1] == 'n' && argv[1][2] == '\0') {
        do_on = 1;
    }

    (void)vmx_query(&vi);

    sh_println(SH_INFO, "VMX probe (M47, Intel VT-x)");

    put_label("  cpuid vmx       : ");
    put_yes_no(vi.cpuid_vmx);
    sh_newline();

    if (!vi.cpuid_vmx) {
        warn("  CPUID.1:ECX[5] = 0: no VT-x exposed by this environment");
        plain("  (QEMU TCG default CPU and -cpu max both look like this)");
        if (do_on) {
            err("vmx on: skipped, forcing it would #UD");
        }
        return SHELL_CONTINUE;
    }

    put_label("  feature control : ");
    put_msr(vi.feature_control, vi.fc_ok);
    if (vi.fc_ok) {
        put_label("  lock=");
        put_yes_no(vi.locked);
        put_label(" vmxon-outside-smx=");
        put_yes_no(vi.vmxon_outside);
    }
    sh_newline();

    put_label("  vmx basic       : ");
    put_msr(vi.basic, vi.basic_ok);
    if (vi.basic_ok) {
        put_label("  vmcs rev=");
        put_hex64((uint64_t)vi.rev, SH_INFO);
    }
    sh_newline();

    put_label("  cr0 fixed       : ");
    if (vi.fixed_ok) {
        put_hex64(vi.cr0_fixed0, SH_INFO);
        put_label(" / ");
        put_hex64(vi.cr0_fixed1, SH_INFO);
    } else {
        sh_print(SH_ERR, "#GP");
    }
    sh_newline();

    put_label("  cr4 fixed       : ");
    if (vi.fixed_ok) {
        put_hex64(vi.cr4_fixed0, SH_INFO);
        put_label(" / ");
        put_hex64(vi.cr4_fixed1, SH_INFO);
    } else {
        sh_print(SH_ERR, "#GP");
    }
    sh_newline();

    put_label("  ctls2 allowed   : ");
    if (vi.ctls2_ok) {
        put_hex64(vi.ctls2, SH_INFO);
        put_label("  ept=");
        put_yes_no(vi.ept);
        put_label(" unrestricted-guest=");
        put_yes_no(vi.unrestricted);
    } else {
        sh_print(SH_ERR, "#GP");
    }
    sh_newline();

    if (vi.ept) {
        put_label("  ept/vpid cap    : ");
        put_msr(vi.ept_cap, vi.eptcap_ok);
        sh_newline();
    }

    if (!vi.fc_ok || !vi.basic_ok || !vi.fixed_ok) {
        warn("  CPUID says VMX, but the VMX MSRs are missing: VMXON is unavailable");
        plain("  (VirtualBox nested VT-x / Hyper-V backend often looks like this)");
    }

    if (do_on) {
        put_label("  vmxon           : ");
        if (vmx_try_enable()) {
            ok("OK (entered VMX root mode, then VMXOFF)");
        } else {
            err("FAILED (#GP / feature bits / firmware lock)");
        }
    } else {
        plain("  hint: 'vmx on' really executes VMXON / VMXOFF");
    }

    return SHELL_CONTINUE;
}