/**
 * @file hexahedron/arch/x86_64/mmu.c
 * @brief MMU logic
 * 
 * 
 * @copyright
 * This file is part of the Hexahedron kernel, which is part of the Ethereal Operating System.
 * It is released under the terms of the BSD 3-clause license.
 * Please see the LICENSE file in the main repository for more details.
 * 
 * Copyright (C) 2025 Samuel Stuart
 */

#include <kernel/mm/vmm.h>
#include <kernel/arch/x86_64/mmu.h>
#include <kernel/arch/x86_64/smp.h>
#include <kernel/task/process.h>
#include <kernel/misc/util.h>
#include <kernel/misc/args.h>
#include <kernel/panic.h>
#include <string.h>

/* The only things we need are a kernel + HHDM structures */
/* This is the initial map we use */
mmu_page_t __mmu_kernel_pml[512] __attribute__((aligned(PAGE_SIZE))) = {0};
static mmu_page_t __mmu_hhdm_pdpt[512] __attribute__((aligned(PAGE_SIZE))) = {0};
static mmu_page_t __mmu_hhdm_pd[128][512] __attribute__((aligned(PAGE_SIZE))) = { 0 };
mmu_page_t __mmu_initial_page_region[3][512] __attribute__((aligned(PAGE_SIZE))) = { 0 };

#define TO_HHDM(x) ((uintptr_t)(x) | MMU_HHDM_REGION)
#define FROM_HHDM(x) ((uintptr_t)(x) & ~MMU_HHDM_REGION)

#define KERNEL_PHYS(x) (uintptr_t)((uintptr_t)(x) - 0xFFFFF00000000000)

// page flags
#define MMU_PAGE_FLAG_PRESENT           ((uint64_t)1 << 0)
#define MMU_PAGE_FLAG_RW                ((uint64_t)1 << 1)
#define MMU_PAGE_FLAG_USER              ((uint64_t)1 << 2)
#define MMU_PAGE_FLAG_WT                ((uint64_t)1 << 3)
#define MMU_PAGE_FLAG_CD                ((uint64_t)1 << 4)
#define MMU_PAGE_FLAG_ACCESSED          ((uint64_t)1 << 5)
#define MMU_PAGE_FLAG_DIRTY             ((uint64_t)1 << 6)
#define MMU_PAGE_FLAG_SIZE              ((uint64_t)1 << 7)
#define MMU_PAGE_FLAG_GLOBAL            ((uint64_t)1 << 8)
#define MMU_PAGE_FLAG_NX                ((uint64_t)1 << 63)

// page address
#define MMU_PAGE_ADDR(pg) ((pg) & (uint64_t)0x000FFFFFFFFFF000ULL)

#define IS_VALID_PHYS(addr) (((pg) & 0x000FFFFFFFFFF000ULL) == 0)

static mmu_page_t *arch_mmu_get_page(mmu_dir_t *dir, uintptr_t virt, bool allow_nonpresent);

/**
 * @brief Check whether an address can be read
 */
static int arch_mmu_pf_readable(uintptr_t addr) {
    if (addr >= MMU_USERSPACE_END) return 0;
    mmu_flags_t fl = arch_mmu_read_flags(NULL, addr);
    return (fl & MMU_FLAG_PRESENT) && (fl & MMU_FLAG_USER);
}

/**
 * @brief Dump the MMU frame
 */
static void arch_mmu_pf_print_frame(uintptr_t ip) {
    // try to look up the RIP
    vmm_space_t *vm = current_cpu->current_context->space;

    // tryAcquire is safe in this context
    if (mutex_tryAcquire(vm->mut)) {
        vmm_memory_range_t *r = vmm_getRange(vm, ip, 1);

        if (r) {
            if (r->vmm_flags & VM_FLAG_FILE) {
                dprintf(ERR, "  0x%llx (%s+0x%x)\n", ip, r->file.node->path, r->file.offset +  (ip - r->start));
            } else if (r->vmm_flags & VM_FLAG_DEVICE) {
                dprintf(ERR, "  0x%llx (device memory)\n", ip);
            } else {
                dprintf(ERR, "  0x%llx (anonymous memory %c%c%c)\n", ip, (r->mmu_flags & MMU_FLAG_PRESENT) ? 'r' : '-', (r->mmu_flags & MMU_FLAG_WRITE) ? 'w' : '-', (r->mmu_flags & MMU_FLAG_NOEXEC) ? '-' : 'x');
            }
        } else {
            dprintf(ERR, "  0x%llx (invalid memory range)\n", ip);
        }

        mutex_release(vm->mut);
    } else {
        dprintf(ERR, "  0x%llx (mutex wuz locked)\n", ip);
    }

}

/**
 * @brief MMU user page fault debugger
 */
void arch_mmu_pf_user(registers_t *regs, uintptr_t cr2) {
    dprintf(ERR, "Could not resolve #PF exception (%p) from IP %04x:%016llX SP %016llX\n", cr2, regs->cs, regs->rip, regs->rsp);
    if (current_cpu->current_thread) {
        dprintf(ERR, "Executing on thread %d\n", current_cpu->current_thread->tid);
    }

    dprintf(ERR, "Process '%s' (PID %d)\n", current_cpu->current_process->name, current_cpu->current_process->pid);

    dprintf(ERR, "RAX %016llX RBX %016llX RCX %016llX RDX %016llX\n", regs->rax, regs->rbx, regs->rcx, regs->rdx);
    dprintf(ERR, "RDI %016llX RSI %016llX RBP %016llX RSP %016llX\n", regs->rdi, regs->rsi, regs->rbp, regs->rsp);
    dprintf(ERR, "R8  %016llX R9  %016llX R10 %016llX R11 %016llX\n", regs->r8, regs->r9, regs->r10, regs->r11);
    dprintf(ERR, "R12 %016llX R13 %016llX R14 %016llX R15 %016llX\n", regs->r12, regs->r13, regs->r14, regs->r15);
    dprintf(ERR, "ERR %016llX RIP %016llX RFL %016llX\n", regs->err_code, regs->rip, regs->rflags);
    dprintf(ERR, "CS %04X DS %04X SS %04X\n", regs->cs, regs->ds, regs->ss);

    dprintf(ERR, "Bytes around exception zone:\n");
    if ((regs->err_code & (1 << 4)) == 0) {
        uintptr_t dump = regs->rip - 4;
        if (arch_mmu_pf_readable(dump) && arch_mmu_pf_readable(dump + 7)) {
            HEXDUMP(dump, 8);
        }
    }

    dprintf(ERR, "Stack trace:\n");
    arch_mmu_pf_print_frame(regs->rip);
    uint64_t *rbp = (uint64_t*)regs->rbp;
    for (int i = 1; i <= 10 && rbp; i++) {
        if ((uintptr_t)rbp & 0x7) break;

        if (!arch_mmu_pf_readable((uintptr_t)rbp)) break;
        if (!arch_mmu_pf_readable((uintptr_t)(rbp + 1))) break;

        if ((uintptr_t)rbp >= 0xDEADD000 && (uintptr_t)rbp <= 0xDEADFFFF) {
            break;
        }

        uint64_t rip = *(rbp + 1);
        arch_mmu_pf_print_frame(rip);
        rbp = (uint64_t*)*rbp;
    }

    // if (kargs_has("--do-core-dump")) {
    //     coredump_process(current_cpu->current_thread, regs);
    //     signal_send(current_cpu->current_process, SIGSTOP);
    //     return;
    // }

    if (!kargs_has("--pf-no-segv")) {
        siginfo_t info = {
            .si_signo = SIGSEGV,
            .si_errno = 0,
            .si_code = (regs->err_code & (1 << 0)) ? SEGV_ACCERR : SEGV_MAPERR,
            .si_addr = (void *)cr2,
        };

        signal_sendThreadInfo(current_cpu->current_thread, SIGSEGV, &info);
        return;
    }

    process_exit(current_cpu->current_process, 1);
}

/**
 * @brief MMU page fault handler
 */
int arch_mmu_pf(uintptr_t useless, registers_t *regs, extended_registers_t *regs_extended) {
    // Build fault flags
    int loc = (regs->cs == 0x08) ?  VMM_FAULT_FROM_KERNEL : VMM_FAULT_FROM_USER;

    int flags = 
        ((regs->err_code & (1 << 0)) ? VMM_FAULT_PRESENT : VMM_FAULT_NONPRESENT) |
        ((regs->err_code & (1 << 1)) ? VMM_FAULT_WRITE : VMM_FAULT_READ) |
        ((regs->err_code & (1 << 4)) ? VMM_FAULT_EXECUTE : 0);
    
    vmm_fault_information_t info = {
        .from = loc,
        .exception_type = flags,
        .address = (uintptr_t)regs_extended->cr2
    };

    if (regs->err_code & ~(0x17)) goto _die;

    // If we have a userspace context, the system can recover it.
    // usercopy turns off interrupts, and it's only valid to do so if copying a userspace
    // address and having setup a userctx. Still, you can't page in memory!
    if (MMU_IS_USER(info.address) && current_cpu->userctx != NULL) {
        // Attempt to process the current fault
        int state = hal_setInterruptState(HAL_INTERRUPTS_ENABLED);
        int res = vmm_fault(&info);
        hal_setInterruptState(state);

        if (res == VMM_FAULT_RESOLVED) {
            return 0;
        }

        // Otherwise this was a bad fault
        dprintf(WARN, "Bad userspace address %p is being recovered\n", info.address);
        arch_restore_userfault(regs, -EFAULT, current_cpu->userctx);
        current_cpu->userctx = NULL;
        return 0;
    }

    // vmm_fault takes a mutex of the space, so it must run with IRQs on
    // if IRQs are not on and this fault is for the kernel, kaboom
    // kernel mode memory is guranteed to always be paged when taken from vmm_map
    if (info.from == VMM_FAULT_FROM_KERNEL && info.address < MMU_USERSPACE_END && !(regs->rflags & (1 << 9))) {
        dprintf(ERR, "Kernel attempted access of usermode pageable memory with IRQs disabled!\n");
        dprintf(ERR, "This is a kernel bug. System calls and device drivers must not access usermode memory without IRQs.\n");
        goto _die;
    }

    int fault_result;
    if (regs->rflags & (1 << 9)) {
        int state = hal_setInterruptState(HAL_INTERRUPTS_ENABLED);
        fault_result = vmm_fault(&info);
        hal_setInterruptState(state);

        if (fault_result == VMM_FAULT_RESOLVED) {
            return 0;
        }
    } else {
        fault_result = vmm_fault(&info);
        if (fault_result == VMM_FAULT_RESOLVED) {
            return 0;
        }
    }

    if (fault_result == VMM_FAULT_BUS && info.from == VMM_FAULT_FROM_USER) {
        siginfo_t bus_info = {
            .si_signo = SIGBUS,
            .si_errno = 0,
            .si_code = BUS_ADRERR,
            .si_addr = (void*)regs_extended->cr2,
        };
        signal_sendThreadInfo(current_cpu->current_thread, SIGBUS, &bus_info);
        return 0;
    }

_die:
    
    if (info.from == VMM_FAULT_FROM_USER) {
        arch_mmu_pf_user(regs, regs_extended->cr2);
        return 0;
    }

    dprintf(ERR, "Could not resolve #PF exception (%p) from IP %04x:%016llX SP %016llX\n", regs_extended->cr2, regs->cs, regs->rip, regs->rsp);
    if (current_cpu->current_thread) {
        dprintf(ERR, "Executing on thread %d\n", current_cpu->current_thread->tid);
    }

    // Prepare
    kernel_panic_prepare(CPU_EXCEPTION_UNHANDLED);

    // Print it out
    dprintf(NOHEADER, COLOR_CODE_RED "*** Page fault at address " COLOR_CODE_RED_BOLD "0x%016llX\n" COLOR_CODE_RED, regs_extended->cr2);

    // Determine fault cause
    int present = (regs->err_code & (1 << 0));
    int write = (regs->err_code & (1 << 1));
    int rsvd = (regs->err_code & (1 << 3));
    int instruction = (regs->err_code & (1 << 4));

    dprintf(NOHEADER, "*** Memory access type: %s%s%s%s\n\n", 
                            (present) ? "PRESENT_IN_MEMORY " : "NOT_PRESENT_IN_MEMORY ",
                            (write) ? "WRITE " : "READ ",
                            (rsvd) ? "RSVD_BIT_SET " : "",
                            (instruction) ? "INSTRUCTION_FETCH " : "");

    dprintf(NOHEADER, "\033[1;31mFAULT REGISTERS:\n\033[0;31m");

    dprintf(NOHEADER, "RAX %016llX RBX %016llX RCX %016llX RDX %016llX\n", regs->rax, regs->rbx, regs->rcx, regs->rdx);
    dprintf(NOHEADER, "RDI %016llX RSI %016llX RBP %016llX RSP %016llX\n", regs->rdi, regs->rsi, regs->rbp, regs->rsp);
    dprintf(NOHEADER, "R8  %016llX R9  %016llX R10 %016llX R11 %016llX\n", regs->r8, regs->r9, regs->r10, regs->r11);
    dprintf(NOHEADER, "R12 %016llX R13 %016llX R14 %016llX R15 %016llX\n", regs->r12, regs->r13, regs->r14, regs->r15);
    dprintf(NOHEADER, "ERR %016llX RIP %016llX RFL %016llX\n\n", regs->err_code, regs->rip, regs->rflags);

    dprintf(NOHEADER, "CS %04X DS %04X SS %04X\n\n", regs->cs, regs->ds, regs->ss);
    dprintf(NOHEADER, "CR0 %08X CR2 %016llX CR3 %016llX\n", regs_extended->cr0, regs_extended->cr2, regs_extended->cr3);
    dprintf(NOHEADER, "GDTR %016llX %04X\n", regs_extended->gdtr.base, regs_extended->gdtr.limit);
    dprintf(NOHEADER, "IDTR %016llX %04X\n", regs_extended->idtr.base, regs_extended->idtr.limit);

    // !!!: not conforming (should call kernel_panic_finalize) but whatever
    // We want to do our own traceback.
extern void arch_panic_traceback(int depth, registers_t *regs);
    arch_panic_traceback(10, regs);

    // Show core processes
    dprintf(NOHEADER, COLOR_CODE_RED_BOLD "\nCPU DATA:\n" COLOR_CODE_RED);

    for (int i = 0; i < MAX_CPUS; i++) {
        if (processor_data[i].cpu_id || !i) {
            // We have valid data here
            if (processor_data[i].current_thread != NULL) {
                dprintf(NOHEADER, COLOR_CODE_RED "CPU%d: Current thread %p (process '%s') - page directory %p\n", i, processor_data[i].current_thread, processor_data[i].current_process->name, processor_data[i].current_context->dir);
            } else {
                dprintf(NOHEADER, COLOR_CODE_RED "CPU%d: No thread available. Page directory %p\n", i, processor_data[i].current_context->dir);
            }
        }
    }


    // Display message
    dprintf(NOHEADER, COLOR_CODE_RED "\nThe kernel will now permanently halt. Connect a debugger for more information.\n");

    // Disable interrupts & halt
    asm volatile ("cli\nhlt");
    for (;;);
}

/**
 * @brief Initialize the base components of the MMU system
 */
void arch_mmu_init() {
    // First build the HHDM structures
    for (int i = 0; i < 128; i++) {
        __mmu_hhdm_pdpt[i] = (KERNEL_PHYS(&__mmu_hhdm_pd[i])) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
        for (int j = 0; j < 512; j++) {
            __mmu_hhdm_pd[i][j] = ((((uint64_t)i) << 30) + (((uint64_t)j) << 21)) | MMU_PAGE_FLAG_SIZE | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
        }
    }

    __mmu_kernel_pml[MMU_PML4_INDEX(MMU_HHDM_REGION)] = (KERNEL_PHYS(__mmu_hhdm_pdpt)) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
    __mmu_kernel_pml[MMU_PML4_INDEX(MMU_KERNEL_REGION)] = (KERNEL_PHYS(__mmu_hhdm_pdpt)) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;

    // Load directory
    arch_mmu_load((mmu_dir_t*)KERNEL_PHYS(__mmu_kernel_pml));

    // AP
    arch_mmu_ap();
}

/**
 * @brief MMU AP initialize
 */
void arch_mmu_ap() {
    // PAT
    asm volatile(
    	"movl $0x277, %%ecx\n"
    	"rdmsr\n"
    	"movw $0x0401, %%dx\n"
    	"wrmsr\n"
    	::: "eax", "ecx", "edx", "memory"
    );

    // Enable WP
    asm volatile (
        "movq %%cr0, %%rax\n"
        "orq $0x10000, %%rax\n"
        "movq %%rax, %%cr0" ::: "rax");
    
    // Enable NXE
    asm volatile (
        "movl $0xC0000080, %%ecx\n"
        "rdmsr\n"
        "orl $0x800, %%eax\n"
        "wrmsr" ::: "eax", "ecx", "edx", "memory"
    );
}

/**
 * @brief Finish initializing the MMU after PMM init
 */
void arch_mmu_finish(pmm_region_t *region) {
    // Calculate kernel size
    pmm_region_t *r = region;
    uintptr_t kstart = 0;
    uintptr_t kend = 0;
    while (r) {
        if (r->type == PHYS_MEMORY_KERNEL) {
            if (r->start < kstart) kstart = r->start;
            if (r->end > kend) kend = r->end;
        }

        r = r->next;
    }


    kstart = PAGE_ALIGN_DOWN(kstart);
    kend = PAGE_ALIGN_UP(kend);


    // Calculate kernel spanning
    size_t kernel_pages = (kend - kstart) / PAGE_SIZE;
    size_t kernel_pts = (kernel_pages >= 512) ? (kernel_pages / 512) + ((kernel_pages%512) ? 1 : 0) : 1;
    kernel_pts++;

    // Lazy
    if ((kernel_pts / 512) / 512 > 1) {
        kernel_panic_extended(MEMORY_MANAGEMENT_ERROR, "mem", "*** Hexahedron is too big - requires %i PDPTs when 1 is given\n", (kernel_pts / 512) / 512);
        __builtin_unreachable();
    }

    // Allocate the PDPT for Hexahedron
    mmu_page_t *kernel_pdpt = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
    assert(kernel_pdpt);
    memset(kernel_pdpt, 0, PAGE_SIZE);

    for (unsigned i = 0; i < (kernel_pts+512) / 512; i++) {
        mmu_page_t *pd = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
        memset(pd, 0, PAGE_SIZE);
        kernel_pdpt[i]  = FROM_HHDM(pd) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
        
        size_t pts_to_map = (kernel_pts - i * 512);
        if (pts_to_map > 512) pts_to_map = 512;
        for (unsigned j = 0; j < pts_to_map; j++) {
            mmu_page_t *pt = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
            memset(pt, 0, PAGE_SIZE);
            pd[j] = FROM_HHDM(pt) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
            
            for (unsigned k = 0; k < 512; k++) {
                pt[k] = ((PAGE_SIZE*512) * j + PAGE_SIZE * k) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
            }
        }
    }

extern uintptr_t __kernel_start;
    __mmu_kernel_pml[MMU_PML4_INDEX(((uintptr_t)&__kernel_start))] = MMU_PAGE_ADDR(FROM_HHDM(kernel_pdpt)) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;

    
    // Finally, fill the rest of the kernel PML with blank PDPTs to allow cloning easier
    for (unsigned i = 256; i < 512; i++) {
        if ((__mmu_kernel_pml[i] & MMU_PAGE_FLAG_PRESENT) == 0) {
            uintptr_t fr = TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
            memset((void*)fr, 0, PAGE_SIZE);
            
            __mmu_kernel_pml[i] = (FROM_HHDM(fr)) | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
        }
    }

    // Flush TLB
    arch_mmu_load((mmu_dir_t*)KERNEL_PHYS(__mmu_kernel_pml));
    current_cpu->current_context->dir = (mmu_dir_t*)(__mmu_kernel_pml);

    hal_registerExceptionHandler(14, arch_mmu_pf);
}

/**
 * @brief Remap a physical address into a virtual address (HHDM-like)
 * @param addr The physical address to map
 * @param size The size of the physical address to map
 * @param flags Remap flags, for your usage in internal tracking
 * @returns Remapped address
 */
uintptr_t arch_mmu_remap_physical(uintptr_t addr, size_t size, int flags) {
    return addr | MMU_HHDM_REGION;
}

/**
 * @brief Unmap a physical address from the HHDM
 * @param addr The virtual address to unmap
 * @param size The size of the virtual address to unmap
 */
void arch_mmu_unmap_physical(uintptr_t addr, size_t size) {
    return; // Nothing to do here.
}

/**
 * @brief Get a page (internal)
 */
mmu_page_t *arch_mmu_get_page(mmu_dir_t *dir, uintptr_t virt, bool allow_nonpresent) {
    if (!dir) dir = arch_mmu_dir();
    mmu_page_t *d = (mmu_page_t*)dir;

    // PDPT
    mmu_page_t *pdpt = NULL;
    
    if ((d[MMU_PML4_INDEX(virt)] & MMU_PAGE_FLAG_PRESENT) == 0) {
        if (!allow_nonpresent) return NULL;

        // Create a new entry
        pdpt = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
        memset(pdpt, 0, PAGE_SIZE);

        d[MMU_PML4_INDEX(virt)] = FROM_HHDM(pdpt) | MMU_PAGE_FLAG_USER | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
    } else {
        pdpt = (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(d[MMU_PML4_INDEX(virt)]));
    }

    // PD
    mmu_page_t *pd = NULL;

    if ((pdpt[MMU_PDPT_INDEX(virt)] & MMU_PAGE_FLAG_PRESENT) == 0) {
        if (!allow_nonpresent) return NULL;

        // Create a new entry
        pd = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
        memset(pd, 0, PAGE_SIZE);

        pdpt[MMU_PDPT_INDEX(virt)] = FROM_HHDM(pd) | MMU_PAGE_FLAG_USER | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
    } else {
        pd = (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(pdpt[MMU_PDPT_INDEX(virt)]));
    }

    // PT
    mmu_page_t *pt = NULL;

    if ((pd[MMU_PAGEDIR_INDEX(virt)] & MMU_PAGE_FLAG_PRESENT) == 0) {
        if (!allow_nonpresent) return NULL;

        pt = (mmu_page_t*)TO_HHDM(pmm_allocatePage(ZONE_DEFAULT));
        memset(pt, 0, PAGE_SIZE);

        pd[MMU_PAGEDIR_INDEX(virt)] = FROM_HHDM(pt) | MMU_PAGE_FLAG_USER | MMU_PAGE_FLAG_RW | MMU_PAGE_FLAG_PRESENT;
    } else {
        pt = (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(pd[MMU_PAGEDIR_INDEX(virt)]));
    }

    return &pt[MMU_PAGETBL_INDEX(virt)];
}

/**
 * @brief Descend into a lower page table
 */
static inline mmu_page_t *arch_mmu_descend(uint64_t ent) {
    if ((ent&1) == 0) return NULL;
    return (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(ent));
}

/**
 * @brief Get a page but don't bother allocating it
 */
static mmu_page_t *arch_mmu_get_page_fast(mmu_dir_t *dir, uintptr_t virt) {
    if (!dir) dir = arch_mmu_dir();
    mmu_page_t *pdpt = arch_mmu_descend(dir[MMU_PML4_INDEX(virt)]);
    if (!pdpt) return NULL;
    mmu_page_t *pd = arch_mmu_descend(pdpt[MMU_PDPT_INDEX(virt)]);
    if (pd == NULL) return NULL;
    mmu_page_t *pt = arch_mmu_descend(pd[MMU_PAGEDIR_INDEX(virt)]);
    if (pt == NULL) return NULL;
    return &pt[MMU_PAGETBL_INDEX(virt)];
}

/**
 * @brief Get a bunch of pages
 * @param dir The directory to get these pages within
 * @param start Pointer to start of pages to get, will be written back to the actual start of the batch
 * @param end Ending pointer to search at
 * @param frames Output frames array
 * @param capacity Capacity of output frames array
 * @returns Number of pages got for this batch
 * 
 * Dear reader, you may ask "why does this function exist?"
 * On a bright winter morning I was profiling GCC using my shit prof tools with bpftrace,
 * and I stumbled upon a flamewall of vmm_clone() taking eons with arch_mmu_get_page().
 * I thought to myself one of the reasons I was losing so much perf is because my lookup functions had no way to signify
 * that the entire PDPT/PD/PT was empty and to skip all of those pages.
 * So I wrote this little silly helper that finds and returns the first batch of pages.
 */
size_t arch_mmu_read_page_span(mmu_dir_t *dir, uintptr_t *start, uintptr_t end, uintptr_t *frames, size_t capacity) {
    if (!dir) dir = arch_mmu_dir();

    while (*start < end) {
        uintptr_t addr = *start;
        assert(MMU_IS_CANONICAL(addr));
        uintptr_t skip = (1ULL << 39) - (addr & ((1ULL << 39) - 1));
        mmu_page_t *pdpt = arch_mmu_descend(dir[MMU_PML4_INDEX(addr)]);

        if (pdpt) {
            skip = (1ULL << 30) - (addr & ((1ULL << 30) - 1));
            assert(!(pdpt[MMU_PDPT_INDEX(addr)] & MMU_PAGE_FLAG_SIZE));

            mmu_page_t *pd = arch_mmu_descend(pdpt[MMU_PDPT_INDEX(addr)]);
            if (pd) {
                skip = (1ULL << 21) - (addr & ((1ULL << 21) - 1));
                assert(!(pd[MMU_PAGEDIR_INDEX(addr)] & MMU_PAGE_FLAG_SIZE));

                mmu_page_t *pt = arch_mmu_descend(pd[MMU_PAGEDIR_INDEX(addr)]);
                if (pt) {
                    size_t index = MMU_PAGETBL_INDEX(addr);
                    size_t count = min(capacity, (size_t)(512 - index));
                    count = min(count, (size_t)((end - addr) / PAGE_SIZE));
                    for (size_t i = 0; i < count; i++) {
                        frames[i] = MMU_PAGE_ADDR(pt[index + i]);
                    }

                    return count;
                }
            }
        }

        *start += min(skip, end - addr);
    }

    return 0;
}

/**
 * @brief Map a physical address to a virtual address
 * @param dir The directory to map in (or NULL for current)
 * @param virt The virtual address to map
 * @param phys The physical address to map to
 * @param flags The flags for the mapping
 */
void arch_mmu_map(mmu_dir_t *dir, uintptr_t virt, uintptr_t phys, mmu_flags_t flags) {
    assert(MMU_IS_CANONICAL(virt));
    virt = PAGE_ALIGN_DOWN(virt);
    
    // Configure the bits in the entry
    mmu_page_t *page = arch_mmu_get_page(dir, virt, true);

    (*page) = (MMU_PAGE_ADDR(phys));

#define TRANSLATE_FLAG(flg,flg2) (*page) |= (flags & flg) ? flg2 : 0;
    TRANSLATE_FLAG(MMU_FLAG_PRESENT, MMU_PAGE_FLAG_PRESENT);
    TRANSLATE_FLAG(MMU_FLAG_WRITE, MMU_PAGE_FLAG_RW);
    TRANSLATE_FLAG(MMU_FLAG_USER, MMU_PAGE_FLAG_USER);
    TRANSLATE_FLAG(MMU_FLAG_NOEXEC, MMU_PAGE_FLAG_NX);
    TRANSLATE_FLAG(MMU_FLAG_GLOBAL, MMU_PAGE_FLAG_GLOBAL);
    TRANSLATE_FLAG(MMU_FLAG_WC, MMU_PAGE_FLAG_SIZE);
    TRANSLATE_FLAG(MMU_FLAG_WT, MMU_PAGE_FLAG_WT);
    TRANSLATE_FLAG(MMU_FLAG_UC, MMU_PAGE_FLAG_CD);
#undef TRANSLATE_FLAG
}

/**
 * @brief Unmap a virtual address (mark it as non-present)
 * @param dir The directory to unmap in (or NULL for current)
 * @param virt The virtual address to unmap
 */
void arch_mmu_unmap(mmu_dir_t *dir, uintptr_t virt) {
    assert(MMU_IS_CANONICAL(virt));

    mmu_page_t *pg = arch_mmu_get_page_fast(dir, virt);
    if (!pg) return;

    (*pg) = 0;
}

/**
 * @brief Unmap consecutive pages
 * @param dir Directory to unmap in, or NULL for current
 * @param start Where to start unmapping from
 * @param count How many pages to unmap
 * @param old_frames Output array of count frame addresses (zero for no backing)
 * Doesn't free memory but gets the frames and zeroes the entries so you can do a TLB shootdown first
 */
void arch_mmu_unmap_pages(mmu_dir_t *dir, uintptr_t start, size_t count, uintptr_t *old_frames) {
    if (!dir) dir = arch_mmu_dir();

    while (count) {
        assert(MMU_IS_CANONICAL(start));
        size_t span = min(count, (size_t)(512 - MMU_PAGETBL_INDEX(start)));
        mmu_page_t *pte = arch_mmu_get_page_fast(dir, start);

        if (pte) {
            for (size_t i = 0; i < span; i++) {
                old_frames[i] = MMU_PAGE_ADDR(pte[i]);
                pte[i] = 0;
            }
        } else {
            // getpage always returns a pointer to the PTE if the PT is present,
            // so if it isn't then the entire PT is not present
            memset(old_frames, 0, span * sizeof(*old_frames));
        }

        count -= span;
        old_frames += span;
        start += span * PAGE_SIZE;
    }
}

/**
 * @brief Get physical address of page
 * @param dir The directory to get the address in
 * @param virt The virtual address to retrieve
 * @returns The physical address or 0x0 if the page is not mapped
 */
uintptr_t arch_mmu_physical(mmu_dir_t *dir, uintptr_t addr) {
    if (addr >= MMU_HHDM_REGION && addr < MMU_HHDM_REGION + MMU_HHDM_SIZE) return FROM_HHDM(addr);

    uintptr_t off = addr & 0xFFF;
    mmu_page_t *page = arch_mmu_get_page_fast(dir, addr);
    if (!page) return 0x0;

    return ((uint64_t)(MMU_PAGE_ADDR(*page))) + off;
}

/**
 * @brief Invalidate a page range
 * @param start Start of page range
 * @param end End of page range
 */
void arch_mmu_invalidate_range(uintptr_t start, uintptr_t end) {
    if (end-start > PAGE_SIZE*16) {
        // reload cr3 instead, its faster
        asm volatile ("movq %%cr3, %%rax\n"
                      "movq %%rax, %%cr3" ::: "rax", "memory");
    } else {
        for (uintptr_t i = start; i < end; i += PAGE_SIZE) {
            asm volatile ("invlpg (%0)" :: "r"(i) : "memory");
        }
    }

    // TLB shootdown other CPUs, only if conditions are met.
    if (start >= MMU_KERNELSPACE_START || (end <= MMU_USERSPACE_END && current_cpu->current_process && current_cpu->current_process->nthreads > 1)) {
        smp_tlbShootdown(start, end-start);
    }
}

/**
 * @brief Retrieve page flags
 * @param dir The directory to get the flags in
 * @param virt The virtual address to retrieve
 * @returns Flags, if the page is not present it just returns 0x0 so @c MMU_FLAG_PRESENT isn't set
 */
mmu_flags_t arch_mmu_read_flags(mmu_dir_t *dir, uintptr_t addr) {
    mmu_page_t *pg = arch_mmu_get_page_fast(dir, addr);
    if (!pg) return 0;

    uint32_t flags = 0x0;

#define MMU_FLAG_CASE(flag1, flag2) flags |= (*(pg) & flag1) ? flag2 : 0
    MMU_FLAG_CASE(MMU_PAGE_FLAG_PRESENT, MMU_FLAG_PRESENT);
    MMU_FLAG_CASE(MMU_PAGE_FLAG_RW, MMU_FLAG_WRITE);
    MMU_FLAG_CASE(MMU_PAGE_FLAG_USER, MMU_FLAG_USER);
    MMU_FLAG_CASE(MMU_PAGE_FLAG_NX, MMU_FLAG_NOEXEC);
    MMU_FLAG_CASE(MMU_PAGE_FLAG_GLOBAL, MMU_FLAG_GLOBAL);
    MMU_FLAG_CASE(MMU_PAGE_FLAG_DIRTY, MMU_FLAG_DIRTY);
#undef MMU_FLAG_CASE

    int index = 0;
    if ((*pg) & MMU_PAGE_FLAG_SIZE) index |= (1 << 2);
    if ((*pg) & MMU_PAGE_FLAG_CD) index |= (1 << 1);
    if ((*pg) & MMU_PAGE_FLAG_WT) index |= 1;

    // !!!: hardcoded PAT
    static int pat_indexes[] = {
        MMU_FLAG_WB,
        MMU_FLAG_WT,
        MMU_FLAG_UC,
        MMU_FLAG_UC,
        MMU_FLAG_WC,
        MMU_FLAG_WT,
        MMU_FLAG_UC,
        MMU_FLAG_UC
    };

    flags |= pat_indexes[index];
    return flags;
}

/**
 * @brief Load new directory
 * @param dir The directory to switch to (PHYSICAL)
 */
void arch_mmu_load(mmu_dir_t *dir) {
    if ((void*)FROM_HHDM(arch_mmu_dir()) == dir) return;

    // !!!: Move directory from HHDM
    dir = (mmu_dir_t*)FROM_HHDM(dir);
    asm volatile ("movq %0, %%cr3" :: "r"((uintptr_t)dir & ~0xFFF));
}

/**
 * @brief Create a new page table directory
 */
mmu_dir_t *arch_mmu_new_dir() { 
    uintptr_t p = pmm_allocatePage(ZONE_DEFAULT);
    memset((void*)TO_HHDM(p), 0, PAGE_SIZE);
    return (mmu_dir_t*)TO_HHDM(p);
}

/**
 * @brief Get the current directory
 */
inline mmu_dir_t *arch_mmu_dir() {
    return current_cpu->current_context->dir;
}

/**
 * @brief Free the page directory
 * @param dir The directory to destroy
 */
void arch_mmu_destroy(mmu_dir_t *dir) {
    // We should free any associated PMM blocks below kernelspace
    for (int i = 0; i < 256; i++) {
        mmu_page_t *pmle = &((mmu_page_t*)dir)[i];
        if (((*pmle) & MMU_PAGE_FLAG_PRESENT) == 0) continue;

        mmu_page_t *pdpt = (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(*pmle));

        for (int j = 0; j < 512; j++) {
            mmu_page_t *pdpte = &pdpt[j];
            if (((*pdpte) & MMU_PAGE_FLAG_PRESENT) == 0) continue;

            mmu_page_t *pd = (mmu_page_t*)TO_HHDM(MMU_PAGE_ADDR(*pdpte));

            for (int k = 0; k < 512; k++) {
                mmu_page_t *pde = &pd[k];
                if (((*pde) & MMU_PAGE_FLAG_PRESENT) == 0) continue;

                pmm_freePage(MMU_PAGE_ADDR(*pde));
                *pde = 0;
            }

            pmm_freePage(MMU_PAGE_ADDR(*pdpte));
            *pdpte = 0;
        }

        pmm_freePage(MMU_PAGE_ADDR(*pmle));
        *pmle = 0;
    }

    pmm_freePage(FROM_HHDM(dir));
}


/**
 * @brief Copy kernel mappings into a new directory
 * @param dir The directory to copy into
 */
void arch_mmu_copy_kernel(mmu_dir_t *dir) {
    memcpy(&dir[256], &__mmu_kernel_pml[256], sizeof(mmu_page_t) * 256);
}

/**
 * @brief Set flags
 * @param dir The directory to set flags in
 * @param i The virtual address
 * @param flags The flags to set
 * @returns 0 on success, 1 on failure
 */
int arch_mmu_setflags(mmu_dir_t *dir, uintptr_t i, mmu_flags_t flags) {
    mmu_page_t *page = arch_mmu_get_page_fast(dir, i);
    if (!page) return 1;

    // The page table exists but this entry has no frame behind it yet
    // It is a demand-paged mapping which hasn't been faulted in
    // If it was marked present here it would break stuff
    if (!MMU_PAGE_ADDR(*page)) return 0;

#define TRANSLATE_FLAG(flg,flg2) if (flags & flg) { (*page) |= flg2; } else { (*page) &= ~(flg2); };
    TRANSLATE_FLAG(MMU_FLAG_PRESENT, MMU_PAGE_FLAG_PRESENT);
    TRANSLATE_FLAG(MMU_FLAG_WRITE, MMU_PAGE_FLAG_RW);
    TRANSLATE_FLAG(MMU_FLAG_USER, MMU_PAGE_FLAG_USER);
    TRANSLATE_FLAG(MMU_FLAG_NOEXEC, MMU_PAGE_FLAG_NX);
    TRANSLATE_FLAG(MMU_FLAG_GLOBAL, MMU_PAGE_FLAG_GLOBAL);
    TRANSLATE_FLAG(MMU_FLAG_WC, MMU_PAGE_FLAG_SIZE);
    TRANSLATE_FLAG(MMU_FLAG_WT, MMU_PAGE_FLAG_WT);
    TRANSLATE_FLAG(MMU_FLAG_UC, MMU_PAGE_FLAG_CD);
#undef TRANSLATE_FLAG

    return 0;
}
