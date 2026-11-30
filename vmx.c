/*
 * A minimal VT-x hypervisor.
 *
 * References: Intel SDM Volume 3 (System Programming Guide, order
 * number 325384-092, June 2026), chapters 26-33.  The pieces used
 * here are: ch. 26 (introduction to VMX), ch. 27 (the VMCS), ch. 28
 * (VMX non-root operation), ch. 29 (VM entries), ch. 30 (VM exits),
 * ch. 31 (EPT and the TLB), ch. 33 (VMX instruction reference), and
 * Appendix A-C (capability MSRs, VMCS field encodings, exit reasons).
 *
 * vmxinit() turns on VMX operation on each CPU at boot.  User programs
 * create and run VMs with the vmcreate, vmsetreg and vmrun system
 * calls (sysvmx.c), in the style of KVM: the kernel handles the exits
 * it must (host interrupts, EFER accesses) and returns every other
 * exit to the user program, which emulates the device or stops.
 *
 * Terminology.  The "host" is xv6 itself (VMX root operation); the
 * "guest" is the code run by VMLAUNCH (VMX non-root operation).  The
 * processor switches between them in hardware: a "VM entry" loads the
 * guest state area of the VMCS, and a "VM exit" saves the guest state
 * back to the VMCS and loads the host state area.
 *
 * A VM has one vCPU, a VMCS, and guest-physical memory backed by EPT.
 * The guest starts in 32-bit protected mode with paging off, which
 * needs the "unrestricted guest" control; the guest's own trampoline
 * switches to 64-bit mode.
 *
 * To keep things simple, a VMCS is loaded (VMPTRLD) only around each
 * VM entry and cleared (VMCLEAR) right after the exit, before host
 * interrupts are re-enabled.  The process may then be rescheduled on
 * any CPU, and every entry is a VMLAUNCH.
 *
 * Life of a VM, in terms of the functions below:
 *
 *   vmcreate()  allocate VMCS + EPT + guest memory, copy the image in,
 *               fill the VMCS (vmcsinit)
 *   vmsetreg()  set the initial guest registers (RIP, RSP, ...)
 *   vmrun()     loop: load VMCS, write host state, VMLAUNCH (vmx_enter
 *               in vmxasm.S), guest runs, VM exit lands in vmx_exit,
 *               read the exit information, VMCLEAR, handle the exit
 *               (vmxhandle) or return it to user space
 *   exit()      calls vmxfreeproc() to free the process's VMs
 */

#include "types.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "mmu.h"
#include "proc.h"
#include "x86.h"
#include "spinlock.h"
#include "vmx.h"
#include "vmxapi.h"

/* Maximum number of VMs in the whole system (all processes). */
#define NVM 4

/*
 * Everything the kernel remembers about one VM.  The hardware-visible
 * state lives in the VMCS page; the fields here are the parts that we
 * keep in ordinary memory between vmrun() calls.
 */
struct vm {
  int used;                /* slot in use; protected by vms.lock */
  struct proc *owner;      /* only this process may use the VM */
  char *vmcs;              /* VMCS page (4 KB, 4 KB-aligned by kalloc) */
  uint64 *ept;             /* EPT PML4 (kernel virtual address) */
  uint64 eptp;             /* EPT pointer: PML4 phys addr | type | walk */
  uint64 memsz;            /* bytes of guest-physical memory */
  /*
   * Guest state kept here between runs, and copied to and from the
   * VMCS around each entry.  The general-purpose registers are not in
   * the VMCS at all: the processor leaves them alone across entry and
   * exit, so vmxasm.S loads and saves them by hand from/to regs.
   * RIP, RSP, RFLAGS and EFER do live in the VMCS (guest-state area).
   */
  struct guestregs regs;
  uint64 rip, rsp, rflags, efer;
  uint flushed;            /* CPUs where INVEPT has run for this EPTP */
  /*
   * HW2. More guest state, saved at each exit: the control registers
   * (vmmem() walks the guest's page tables with them), and what
   * interrupt injection needs.
   */
  /*
   * Copies of the GUEST_CR0, GUEST_CR3 and GUEST_CR4 fields, which every
   * exit fills with the guest's real control registers (SDM 30.3.1).
   * vmmem() needs CR0.PG and CR3 to walk the guest's page tables, and it
   * runs between vmrun() calls, when no VMCS is current and VMREAD would
   * fail, so they are saved here.
   */
  uint64 cr0, cr3, cr4;
  /*
   * Copy of the guest interruptibility-state field (SDM 27.4.2, Table
   * 27-3), saved at each exit (SDM 30.3.4): bit 0 is blocking by STI,
   * bit 1 blocking by MOV SS.  vmxinject() reads it to decide whether
   * an interrupt may be injected.  It is never written back: the VMCS
   * keeps its own copy of the field across VMCLEAR and VMPTRLD.
   */
  uint intrstate;          /* guest interruptibility state (STI, MOV SS) */
  /*
   * The original-event identification field (called IDT-vectoring
   * information in older SDMs; SDM 27.9.3, Table 27-21) and the
   * original-event error code, saved at the last exit.  Bit 31 of
   * idtvec set means the exit interrupted the delivery of that event
   * through the guest's IDT; vmxinject() delivers it again on the next
   * entry and then zeroes idtvec.
   */
  uint idtvec, idterr;     /* event being delivered when the guest exited */
  /*
   * The VM-exit instruction length of that exit.  For an exit during the
   * delivery of a software interrupt or exception (INT n, INT3, INTO,
   * INT1) it is the length of that instruction (SDM 30.2.5), which
   * re-injection needs (see vmxinject()).
   */
  uint idtlen;             /* its instruction length (software events) */
  /*
   * The primary processor-based controls computed by vmcsinit().
   * vmxinject() rewrites the VMCS field from this value on every entry,
   * adding interrupt-window exiting only when it is needed, so that the
   * control is off again once the interrupt has been injected.
   */
  uint cpuctl;             /* primary processor-based controls, from vmcsinit */
  /*
   * 256 bits, one per vector, like the interrupt request register (IRR)
   * of a local APIC (SDM 13.8.4): bit v % 64 of pending[v / 64] says
   * that vector v waits to be injected.  Requests for a vector that is
   * already pending collapse into its one bit, as in the IRR.
   */
  uint64 pending[4];       /* external interrupts to inject: a bit per vector */
  /*
   * The host's tick count (ticks, trap.c) when vmrun() was called; the
   * EXIT_EXTERNAL_INTR case of vmxhandle() compares it with ticks.
   */
  uint starttick;          /* host ticks when vmrun() was called */
};

/*
 * HW2 functions, defined at the end of this file.  vmxcpuid() and
 * vmxinject() are called from your vmxhandle() and vmrun().
 */
static char *gpa2kva(struct vm *vm, uint64 gpa);
static int gva2gpa(struct vm *vm, uint64 gva, uint64 *gpa);
static void vmxcpuid(struct vm *vm);
static void vmxinject(struct vm *vm);

/* The table of VMs, with one lock that protects the used/owner fields. */
static struct {
  struct spinlock lock;
  struct vm vm[NVM];
} vms = { .lock = { .name = "vms" } };

/* VMCS revision identifier from IA32_VMX_BASIC; same on every CPU. */
static uint vmcs_revision;

/* The kernel's IDT (trap.c); the host IDTR base on every VM exit. */
extern struct gatedesc idt[];
/* Exit entry point in vmxasm.S; the processor jumps here on VM exit. */
extern char vmx_exit[];
/* Assembly VM entry (vmxasm.S): returns 0 after an exit, -1 on failure. */
int vmx_enter(struct guestregs *regs, int launched);

/*
 * Execute CPUID with the given leaf (and subleaf 0).  Used by
 * vmxinit() to test for VMX support.
 */
static inline void
cpuid_insn(uint leaf, uint *a, uint *b, uint *c, uint *d)
{
  asm volatile("cpuid" : "=a" (*a), "=b" (*b), "=c" (*c), "=d" (*d)
               : "a" (leaf), "c" (0));
}

/*
 * Wrappers for the VMX instructions (SDM ch. 33).
 *
 * VMX instructions report failure in CF (VMfailInvalid: no current
 * VMCS or bad operand) or ZF (VMfailValid: the error number is in the
 * VM-instruction error field of the current VMCS); setna captures
 * either (it sets the byte when CF=1 or ZF=1).
 *
 * VMXON enters VMX operation.  pa is the physical address of the
 * VMXON region.  The instruction takes a memory operand holding that
 * address, hence the "m" constraint.  Called only by vmxinit().
 */
static inline int
vmxon(uint64 pa)
{
  uchar fail;
  asm volatile("vmxon %1; setna %0" : "=q" (fail) : "m" (pa) : "cc", "memory");
  return fail ? -1 : 0;
}

/*
 * VMCLEAR: write any cached VMCS data back to memory, mark the VMCS
 * "clear" (so the next entry must be VMLAUNCH), and, if pa is the
 * current VMCS, make no VMCS current.  Called by vmcreate() and after
 * every exit in vmrun().
 */
static inline int
vmclear(uint64 pa)
{
  uchar fail;
  asm volatile("vmclear %1; setna %0" : "=q" (fail) : "m" (pa) : "cc", "memory");
  return fail ? -1 : 0;
}

/*
 * VMPTRLD: make the VMCS at physical address pa the current VMCS of
 * this CPU.  VMREAD/VMWRITE/VMLAUNCH all operate on the current VMCS.
 */
static inline int
vmptrld(uint64 pa)
{
  uchar fail;
  asm volatile("vmptrld %1; setna %0" : "=q" (fail) : "m" (pa) : "cc", "memory");
  return fail ? -1 : 0;
}

/*
 * VMREAD: read the field with the given encoding (vmx.h) from the
 * current VMCS.  The VMCS has an implementation-specific layout, so
 * software must use this instruction rather than touch the page.
 * We do not check for failure: callers only read valid fields of a
 * loaded VMCS.
 */
static inline uint64
vmread(uint64 field)
{
  uint64 val;
  asm volatile("vmread %1, %0" : "=r" (val) : "r" (field) : "cc");
  return val;
}

/*
 * VMWRITE: write val to a field of the current VMCS.  A failure means
 * a bug (bad encoding, read-only field, or no current VMCS), so print
 * the VM-instruction error and panic.
 */
static void
vmwrite(uint64 field, uint64 val)
{
  uchar fail;
  asm volatile("vmwrite %2, %1; setna %0" : "=q" (fail) : "r" (field), "r" (val) : "cc");
  if(fail){
    cprintf("vmwrite 0x%x = 0x%x: error %d\n", field, val,
            (int)vmread(VM_INSTRUCTION_ERROR));
    panic("vmwrite");
  }
}

/*
 * INVEPT: invalidate cached guest-physical translations derived from
 * EPT (SDM 31.4.3.1).  type selects single-context (one EPTP) or
 * all-context.  The instruction takes a 128-bit descriptor in memory:
 * the EPTP in the low 64 bits and 64 reserved bits.
 */
static inline int
invept(uint64 type, uint64 eptp)
{
  struct { uint64 eptp, reserved; } desc = { eptp, 0 };
  uchar fail;
  asm volatile("invept %1, %2; setna %0" : "=q" (fail) : "m" (desc), "r" (type)
               : "cc", "memory");
  return fail ? -1 : 0;
}

/*
 * Enter VMX operation on this CPU.  Called from mpmain() on every CPU.
 * On success sets mycpu()->vmx_ok; on any failure prints a message and
 * leaves the flag clear, so vmcreate()/vmrun() will refuse to work.
 * The steps follow SDM 26.7 ("Enabling and Entering VMX Operation").
 */
void
vmxinit(void)
{
  /* HW1 part 1: write this function; see HW1.md. */
  uint a, b, c, d;
  uint64 fc, cr0, cr4;
  int id = cpuid();
  char *region;

  /* CPUID.1:ECX.VMX[bit 5] says whether the CPU has VT-x at all. */
  cpuid_insn(1, &a, &b, &c, &d);
  if(!(c & CPUID1_ECX_VMX)){
    cprintf("cpu%d: no VMX support\n", id);
    return;
  }

  /*
   * IA32_FEATURE_CONTROL gates VMXON.  Once its lock bit is set it
   * cannot be changed until reset, and VMXON faults unless the
   * "enable VMX outside SMX" bit is set.  The firmware normally
   * enables VMX and locks this MSR; if it left the MSR unlocked we
   * can set the bits ourselves.  This MSR exists only when CPUID
   * reports VMX, so the read is safe here.
   */
  fc = rdmsr(MSR_IA32_FEATURE_CONTROL);
  if(!(fc & FEATURE_CONTROL_LOCKED)){
    fc |= FEATURE_CONTROL_LOCKED | FEATURE_CONTROL_VMXON_OUTSIDE_SMX;
    wrmsr(MSR_IA32_FEATURE_CONTROL, fc);
  }
  if(!(fc & FEATURE_CONTROL_VMXON_OUTSIDE_SMX)){
    cprintf("cpu%d: VMX disabled by firmware\n", id);
    return;
  }
  
  /*
   * In VMX operation CR0 and CR4 must obey the fixed-bit MSRs
   * (for example CR0.NE = 1 and CR4.VMXE = 1).  FIXED0 lists the bits
   * that must be 1 (a bit set in FIXED0 must be 1), and FIXED1 lists
   * the bits that may be 1 (a bit clear in FIXED1 must be 0).  So OR
   * in FIXED0, then AND with FIXED1.  VMXON fails otherwise
   * (SDM 26.8).  CR4.VMXE must be set before VMXON is executed.
   */
  cr0 = rcr0();
  cr0 |= rdmsr(MSR_IA32_VMX_CR0_FIXED0);
  cr0 &= rdmsr(MSR_IA32_VMX_CR0_FIXED1);
  lcr0(cr0);
  cr4 = rcr4() | CR4_VMXE;
  cr4 |= rdmsr(MSR_IA32_VMX_CR4_FIXED0);
  cr4 &= rdmsr(MSR_IA32_VMX_CR4_FIXED1);
  lcr4(cr4);

  /*
   * The VMXON region must start with the VMCS revision identifier
   * (bits 30:0 of IA32_VMX_BASIC; bit 31 of the region must be 0).
   * VMXON also requires the region to be 4 KB-aligned (SDM 27.11.5),
   * which a kalloc() page is.  Zero it first so the rest is
   * deterministic.  Each CPU keeps its region while VMX is on.
   */
  vmcs_revision = rdmsr(MSR_IA32_VMX_BASIC) & 0x7FFFFFFF;
  if((region = kalloc()) == 0){
    cprintf("cpu%d: no memory for the VMXON region\n", id);
    return;
  }
  memset(region, 0, PGSIZE);
  *(uint*)region = vmcs_revision;

  *(uint*)region = vmcs_revision;
  /* VMXON takes the region's physical address. */
  if(vmxon(V2P(region)) < 0){
    cprintf("cpu%d: vmxon failed\n", id);
    kfree(region);
    return;
  }
  cpus[id].vmx_ok = 1;
  cprintf("cpu%d: VMX enabled\n", id);
}

/*
 * Compute a legal value for a VM-execution/exit/entry control field.
 *
 * Each control capability MSR (SDM Appendix A.3-A.5) has two halves:
 * the low 32 bits are the "allowed-0 settings" (a bit that is 1 here
 * must be 1 in the control: the CPU requires it), and the high 32 bits
 * are the "allowed-1 settings" (a bit that is 0 here must be 0 in the
 * control: the CPU doesn't support it).
 *
 * Combine the controls we want with those the CPU requires (the
 * allowed-0 settings, in the low half of the capability MSR), and
 * check that the CPU allows all we want (allowed-1, the high half).
 *
 * msr is the capability MSR, want the bits we need, and *ctl receives
 * the value to write to the VMCS.  Returns 0, or -1 if some wanted
 * control is unsupported.  Called only by vmcsinit().
 */
static int
adjustctl(uint msr, uint want, uint *ctl)
{
  /* HW1 part 3: write this function; see HW1.md. */
  uint64 cap = rdmsr(msr);
  /* Force on the required bits, then mask off unsupported ones. */
  uint v = (want | (uint)cap) & (uint)(cap >> 32);

  /* If masking dropped a bit we asked for, the CPU can't do it. */
  if((v & want) != want){
    cprintf("vmx: controls 0x%x unsupported (MSR 0x%x)\n",
            (uint64)(want & ~v), (uint64)msr);
    return -1;
  }
  *ctl = v;
  return 0;
}

/*
 * Write the four VMCS fields that describe one guest segment register:
 * selector, base, limit and access rights.  seg is a SEG_* index from
 * vmx.h.  The VMCS field encodings are laid out so that segment i's
 * fields are at the ES field + 2*i (see vmx.h), which this function
 * relies on.  Unlike real segment registers, the VMCS holds the
 * "hidden" descriptor cache explicitly, so we must fill it in even
 * though no GDT exists in the guest yet (SDM 27.4.1).
 */
static void
guestseg(int seg, uint sel, uint64 base, uint limit, uint ar)
{
  vmwrite(GUEST_ES_SELECTOR + 2*seg, sel);
  vmwrite(GUEST_ES_BASE + 2*seg, base);
  vmwrite(GUEST_ES_LIMIT + 2*seg, limit);
  vmwrite(GUEST_ES_AR_BYTES + 2*seg, ar);
}

/*
 * Fill in the current VMCS for a new VM.  The VMCS must have been
 * VMCLEARed and VMPTRLDed by the caller (vmcreate()).  The VMCS has
 * six areas (SDM 27.4-27.9): guest state, host state, VM-execution
 * controls, VM-exit controls, VM-entry controls, and VM-exit
 * information.  This function sets up everything that is constant for
 * the life of the VM; the rest (host state, RIP, RSP, RFLAGS, EFER)
 * is rewritten by vmrun() before each entry.  Returns 0, or -1 if the
 * CPU lacks a control we need.
 */
static int
vmcsinit(struct vm *vm)
{
  /* HW1 part 3: write this function; see HW1.md. */
  uint pin, cpu, cpu2, exitctl, entryctl;
  /*
   * IA32_VMX_BASIC bit 55 says that the "TRUE" capability MSRs exist.
   * They report the real default-1 controls; the older MSRs force
   * some bits (like CR3-load exiting) to 1 on old CPUs.
   */
  int t = (rdmsr(MSR_IA32_VMX_BASIC) & VMX_BASIC_TRUE_CTLS) != 0;
  uint64 cr0, cr4;
  int seg;

  /*
   * Compute all five control words.  See SDM 27.6 (execution
   * controls), 27.7 (exit controls) and 27.8 (entry controls).
   */
  if(adjustctl(t ? MSR_IA32_VMX_TRUE_PINBASED_CTLS : MSR_IA32_VMX_PINBASED_CTLS,
               /*
                * Pin-based: exit on external interrupts (so the host
                * kernel, not the guest, handles them) and on NMIs.
                */
               PIN_EXTINT_EXITING | PIN_NMI_EXITING, &pin) < 0 ||
     adjustctl(t ? MSR_IA32_VMX_TRUE_PROCBASED_CTLS : MSR_IA32_VMX_PROCBASED_CTLS,
               /*
                * Primary processor-based: exit on HLT, exit on every
                * IN/OUT (no I/O bitmap), and enable the secondary
                * controls word, which holds EPT and unrestricted guest.
                */
               CPU_HLT_EXITING | CPU_UNCOND_IO_EXITING | CPU_ACTIVATE_SECONDARY,
               &cpu) < 0 ||
     adjustctl(MSR_IA32_VMX_PROCBASED_CTLS2,
               /*
                * Secondary: nested paging via EPT, and unrestricted
                * guest (lets the guest run with CR0.PE/PG off, i.e.
                * real or paging-less protected mode).  Unrestricted
                * guest requires EPT.
                */
               CPU2_ENABLE_EPT | CPU2_UNRESTRICTED_GUEST, &cpu2) < 0 ||
     adjustctl(t ? MSR_IA32_VMX_TRUE_EXIT_CTLS : MSR_IA32_VMX_EXIT_CTLS,
               /*
                * Exit: the host is a 64-bit kernel, so the processor
                * must return to 64-bit mode (HOST_ADDR_SPACE_SIZE);
                * save the guest's EFER into the VMCS on exit and load
                * the host's EFER from the VMCS.  "Acknowledge
                * interrupt on exit" is deliberately not set.
                */
               EXIT_HOST_ADDR_SPACE_SIZE | EXIT_SAVE_IA32_EFER |
               EXIT_LOAD_IA32_EFER, &exitctl) < 0 ||
     adjustctl(t ? MSR_IA32_VMX_TRUE_ENTRY_CTLS : MSR_IA32_VMX_ENTRY_CTLS,
               /*
                * Entry: load the guest's EFER from the VMCS.  The
                * "IA-32e mode guest" bit is set later, in vmrun(),
                * according to the guest's EFER.LMA.
                */
               ENTRY_LOAD_IA32_EFER, &entryctl) < 0)
    return -1;

  /*
   * Without the TRUE capability MSRs these may be forced on; the
   * guest's trampoline would then exit on MOV to CR3.  Our run loop
   * has no code to emulate CR accesses or to build I/O or MSR bitmaps,
   * so fail rather than run a VM that would behave unexpectedly.
   */
  if(cpu & (CPU_CR3_LOAD_EXITING | CPU_CR3_STORE_EXITING |
            CPU_USE_IO_BITMAPS | CPU_USE_MSR_BITMAPS)){
    cprintf("vmx: CPU forces unwanted exiting controls 0x%x\n", (uint64)cpu);
    return -1;
  }

  /*
   * Control fields.  No MSR bitmap, so every RDMSR/WRMSR exits;
   * unconditional I/O exiting, so every IN/OUT exits.
   */
  vmwrite(PIN_BASED_VM_EXEC_CONTROL, pin);
  vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpu);
  /*
   * HW2: keep the base value.  vmxinject() writes this field again
   * before every entry, as cpuctl plus, when needed, interrupt-window
   * exiting; it needs the value without that bit to turn it off.
   */
  vm->cpuctl = cpu;  /* vmrun() adds interrupt-window exiting to it */
  vmwrite(SECONDARY_VM_EXEC_CONTROL, cpu2);
  vmwrite(VM_EXIT_CONTROLS, exitctl);
  vmwrite(VM_ENTRY_CONTROLS, entryctl);

  /*
   * The exception bitmap has one bit per exception vector 0-31; a set
   * bit makes that exception cause a VM exit instead of being
   * delivered through the guest's IDT (SDM 27.6.3).  HW1's hello-world
   * guest had no IDT, so it set every bit: each guest exception then
   * exited with its vector, error code and RIP instead of escalating to
   * a triple fault.  An xv6 guest handles its own exceptions (page
   * faults, the system-call trap), so here no exception exits.  A guest
   * without an IDT that faults now triple faults (EXIT_TRIPLE_FAULT).
   */
  /*
   * With a bit set, the hypervisor would have to hand each such
   * exception back to the guest by injecting it (SDM 29.6), at the cost
   * of a VM exit every time.  With the bitmap clear, the CPU delivers
   * exceptions itself, through the IDT that the guest loaded with LIDT.
   * (INT $64, xv6's system call, is a software interrupt, not an
   * exception, so the bitmap never applies to it; SDM 28.2.)
   */
  vmwrite(EXCEPTION_BITMAP, 0);
  /*
   * For page faults the mask/match pair further filters which error
   * codes exit; with all bits set in the bitmap, mask = match = 0
   * means "every page fault exits" (SDM 27.6.3).
   */
  vmwrite(PAGE_FAULT_ERROR_CODE_MASK, 0);
  vmwrite(PAGE_FAULT_ERROR_CODE_MATCH, 0);

  /* No CR3-target values (they would let some MOV to CR3 skip exiting). */
  vmwrite(CR3_TARGET_COUNT, 0);
  /* No MSR save/load lists on exit or entry. */
  vmwrite(VM_EXIT_MSR_STORE_COUNT, 0);
  vmwrite(VM_EXIT_MSR_LOAD_COUNT, 0);
  vmwrite(VM_ENTRY_MSR_LOAD_COUNT, 0);
  /* Don't inject any event (interrupt/exception) on VM entry. */
  vmwrite(VM_ENTRY_INTR_INFO_FIELD, 0);
  /* Tell the processor where this guest's EPT lives (SDM 27.6.11). */
  vmwrite(EPT_POINTER, vm->eptp);

  /*
   * The guest/host mask says which CR0/CR4 bits are owned by the host:
   * guest writes to an owned bit that differ from the read shadow
   * cause an exit, and guest reads of an owned bit return the shadow
   * value.  The host owns CR4.VMXE: the guest reads it as 0 and can't
   * change it.  (The real CR4.VMXE must stay 1 while in VMX
   * operation, see GUEST_CR4 below.)  CR0 has no owned bits, so the
   * guest may freely change CR0.PG, CR0.PE etc.
   */
  vmwrite(CR0_GUEST_HOST_MASK, 0);
  vmwrite(CR0_READ_SHADOW, 0);
  vmwrite(CR4_GUEST_HOST_MASK, CR4_VMXE);
  vmwrite(CR4_READ_SHADOW, 0);

  /*
   * Where the processor resumes the host after every VM exit.  This
   * never changes, so it is written once here.  (HOST_RSP is written
   * by vmx_enter on every entry, since it depends on the stack depth.)
   */
  vmwrite(HOST_RIP, (uint64)vmx_exit);

  /*
   * Guest state: flat 32-bit protected mode with paging off.
   * Unrestricted guest allows CR0.PE and CR0.PG to differ from the
   * fixed-bit MSRs; every other fixed bit still applies.
   * So start from PE|ET|NE, force on any other FIXED0 bits (except
   * PE and PG), and mask with FIXED1.  NE is required by FIXED0.
   */
  cr0 = CR0_PE | CR0_ET | CR0_NE;
  cr0 |= rdmsr(MSR_IA32_VMX_CR0_FIXED0) & ~(uint64)(CR0_PE | CR0_PG);
  cr0 &= rdmsr(MSR_IA32_VMX_CR0_FIXED1);

  /*
   * CR4 in the VMCS must satisfy the fixed bits too, and since the CPU
   * is in VMX operation, VMXE must be 1 in the real CR4; the guest
   * sees it as 0 through the read shadow set above.
   */
  cr4 = CR4_VMXE | rdmsr(MSR_IA32_VMX_CR4_FIXED0);
  cr4 &= rdmsr(MSR_IA32_VMX_CR4_FIXED1);
  vmwrite(GUEST_CR0, cr0);
  /* CR3 is irrelevant until the guest turns paging on. */
  vmwrite(GUEST_CR3, 0);
  vmwrite(GUEST_CR4, cr4);
  /* DR7 reset value (bit 10 is reserved-1): no hardware breakpoints. */
  vmwrite(GUEST_DR7, 0x400);

  /*
   * Segments (SDM 27.4.1).  CS is a flat 32-bit code segment with
   * selector 0x08, and ES/SS/DS/FS/GS are flat 32-bit data segments
   * with selector 0x10; base 0, limit 4 GB.  The selector values are
   * only labels here since the guest has no GDT, but they match the
   * layout the guest's own GDT will use.
   */
  guestseg(SEG_CS, 0x08, 0, 0xFFFFFFFF, AR_CODE32);
  for(seg = SEG_ES; seg <= SEG_GS; seg++)
    if(seg != SEG_CS)
      guestseg(seg, 0x10, 0, 0xFFFFFFFF, AR_DATA32);
  /*
   * LDTR is marked unusable (as after reset, no LDT), and TR must be
   * valid for VM entry: a busy TSS (32-bit, limit 0xFFFF) is the
   * simplest value that passes the guest-state checks of SDM 29.3.1.2.
   */
  guestseg(SEG_LDTR, 0, 0, 0, AR_UNUSABLE);
  guestseg(SEG_TR, 0, 0, 0xFFFF, AR_TSS32_BUSY);

  /* The guest has no GDT or IDT until it loads its own. */
  vmwrite(GUEST_GDTR_BASE, 0);
  vmwrite(GUEST_GDTR_LIMIT, 0);
  vmwrite(GUEST_IDTR_BASE, 0);
  vmwrite(GUEST_IDTR_LIMIT, 0);

  /*
   * Non-register guest state (SDM 27.4.2).  Interruptibility 0 means
   * no blocking by STI/MOV SS; activity state 0 means "active" (not
   * halted).  Pending debug exceptions must be consistent with that.
   */
  vmwrite(GUEST_INTERRUPTIBILITY_INFO, 0);
  vmwrite(GUEST_ACTIVITY_STATE, 0);
  vmwrite(GUEST_PENDING_DBG_EXCEPTIONS, 0);
  /* No shadow VMCS: the link pointer must be all ones. */
  vmwrite(VMCS_LINK_POINTER, ~0ULL);
  /* Remaining MSR-backed guest state: all zero. */
  vmwrite(GUEST_IA32_DEBUGCTL, 0);
  vmwrite(GUEST_SYSENTER_CS, 0);
  vmwrite(GUEST_SYSENTER_ESP, 0);
  vmwrite(GUEST_SYSENTER_EIP, 0);
  return 0;
}

/*
 * Host state the processor loads on VM exit (SDM 27.5, 30.5).  It
 * depends on the CPU and the current process, so it is written before
 * every entry: after a VMCLEAR the process may resume on a different
 * CPU, which has a different TSS, GDT and per-CPU base, and different
 * processes have different page tables (CR3).
 *
 * Called by vmrun() with interrupts off and the VMCS current.
 */
static void
vmxhoststate(void)
{
  /* HW1 part 4: write this function; see HW1.md. */
  struct cpu *c = mycpu();

  /* Control registers: the kernel's own, so exits land in the kernel. */
  vmwrite(HOST_CR0, rcr0());
  /* The current process's page table; the kernel half is shared. */
  vmwrite(HOST_CR3, rcr3());
  vmwrite(HOST_CR4, rcr4());

  /*
   * Selectors.  Host selectors must have RPL = 0 and TI = 0, and CS
   * and TR must be nonzero.  CS is the kernel code segment; the data
   * segment registers are not used in 64-bit mode so a null selector
   * is fine (allowed since the host is 64-bit).
   */
  vmwrite(HOST_CS_SELECTOR, SEG_KCODE << 3);
  vmwrite(HOST_SS_SELECTOR, 0);
  vmwrite(HOST_DS_SELECTOR, 0);
  vmwrite(HOST_ES_SELECTOR, 0);
  vmwrite(HOST_FS_SELECTOR, 0);
  vmwrite(HOST_GS_SELECTOR, 0);
  vmwrite(HOST_TR_SELECTOR, SEG_TSS << 3);

  /*
   * Segment bases.  FS/GS bases live in MSRs, and a VM exit loads them
   * from these fields, so we write back the current values and the
   * exit leaves them unchanged.  (xv6-64 does not use them for per-CPU
   * data; mycpu() finds the CPU from its local APIC id.)  The exit
   * does not read the TR, GDTR or IDTR from memory; it takes their
   * bases from these fields, so they must name this CPU's TSS and GDT
   * and the kernel's IDT.
   */
  vmwrite(HOST_FS_BASE, rdmsr(MSR_IA32_FS_BASE));
  vmwrite(HOST_GS_BASE, rdmsr(MSR_IA32_GS_BASE));
  vmwrite(HOST_TR_BASE, (uint64)&c->ts);
  vmwrite(HOST_GDTR_BASE, (uint64)c->gdt);
  vmwrite(HOST_IDTR_BASE, (uint64)idt);

  /* The kernel does not use SYSENTER; load zeros on exit. */
  vmwrite(HOST_IA32_SYSENTER_CS, 0);
  vmwrite(HOST_IA32_SYSENTER_ESP, 0);
  vmwrite(HOST_IA32_SYSENTER_EIP, 0);
  /* Loaded on exit because we set EXIT_LOAD_IA32_EFER in vmcsinit(). */
  vmwrite(HOST_IA32_EFER, rdmsr(EFER_MSR));
}

/*
 * Return the address of the EPT entry that maps guest-physical
 * address gpa.  If alloc is set, create any missing EPT tables.
 * Returns 0 if a table is missing and alloc is clear, or on
 * out-of-memory.
 *
 * EPT uses the same 4-level radix structure as ordinary x86-64 page
 * tables (SDM 31.3.2): 9 bits of the guest-physical address select an
 * entry at each level, starting from bits 47:39 at the PML4 and
 * ending at bits 20:12 in the page table, with the low 12 bits as the
 * page offset.  An entry is "present" if any of its R/W/X bits is set.
 * Used by vmcreate() to map guest memory and to load the image.
 */
static uint64*
eptwalk(uint64 *pml4, uint64 gpa, int alloc)
{
  /* HW1 part 2: write this function; see HW1.md. */
  uint64 *table = pml4, *e;
  char *next;
  int level;

  /*
   * Walk levels 3 (PML4), 2 (PDPT) and 1 (PD); level 0, the page
   * table, is indexed after the loop.  Index = 9 bits starting at
   * bit 12 + 9*level.
   */
  for(level = 3; level > 0; level--){
    e = &table[(gpa >> (12 + 9*level)) & 0x1FF];
    if(*e & EPT_RWX){
      /* Present: descend.  The entry holds a physical address. */
      table = (uint64*)P2V(EPT_ADDR(*e));
    } else {
      if(!alloc || (next = kalloc()) == 0)
        return 0;
      /* kalloc() doesn't zero; a non-zero junk entry would look present. */
      memset(next, 0, PGSIZE);
      /*
       * Non-leaf entries grant R/W/X so that only the leaf entry
       * restricts permissions (the effective permission is the AND
       * over all levels).
       */
      *e = V2P(next) | EPT_RWX;
      table = (uint64*)next;
    }
  }
  /* Level 0: index the page table */
  e = &table[(gpa >> 12) & 0x1FF];
  if (!alloc && !(*e & EPT_RWX))
    return 0;
  return e;
}

/*
 * Free an EPT table, the tables below it, and the guest memory they
 * map.  level is 3 for the PML4 and 0 for a page table (the leaf
 * level, whose entries point to guest memory pages rather than to
 * further tables).  Called by vmfree().
 */
static void
eptfree(uint64 *table, int level)
{
  int i;

  for(i = 0; i < 512; i++){
    /* Skip entries that were never populated. */
    if(!(table[i] & EPT_RWX))
      continue;
    if(level > 0)
      eptfree((uint64*)P2V(EPT_ADDR(table[i])), level - 1);
    else
      kfree((char*)P2V(EPT_ADDR(table[i])));
  }
  /* Free this table page itself after its children. */
  kfree((char*)table);
}

/*
 * Release a VM.  The VMCS must not be current on any CPU, which holds
 * whenever the owner is not inside vmrun() (vmrun() VMCLEARs before
 * it returns).  Called by vmcreate() on failure and vmxfreeproc().
 * Safe to call on a partly constructed VM: pointers not yet allocated
 * are null (vmcreate() memsets the struct).
 */
static void
vmfree(struct vm *vm)
{
  /* Free the EPT tree and all guest pages, then the VMCS page. */
  if(vm->ept)
    eptfree(vm->ept, 3);
  if(vm->vmcs)
    kfree(vm->vmcs);
  /* Mark the slot reusable only after its resources are gone. */
  acquire(&vms.lock);
  vm->ept = 0;
  vm->vmcs = 0;
  vm->owner = 0;
  vm->used = 0;
  release(&vms.lock);
}

/*
 * Look up VM id and check that the calling process owns it, so one
 * process cannot touch another's VM.  Returns 0 if invalid.
 */
static struct vm*
getvm(int id)
{
  if(id < 0 || id >= NVM || !vms.vm[id].used || vms.vm[id].owner != myproc())
    return 0;
  return &vms.vm[id];
}

/*
 * Create a VM with memsz bytes of zeroed guest-physical memory and
 * copy image to guest-physical address VM_LOAD_ADDR.  Returns a VM
 * id, or -1.  Called from the vmcreate system call (sysvmx.c); image
 * is a kernel copy of the guest binary.
 */
int
vmcreate(char *image, int len, int memsz)
{
  struct vm *vm;
  uint64 gpa, *pte, need;
  char *mem;
  int id, n, off, r, i;

  /* HW1 part 2: write this function; see HW1.md. */
  /* The image must fit in guest memory above its load address. */
  if(memsz <= 0 || memsz > VM_MAXMEM || len < 0 || VM_LOAD_ADDR + len > memsz)
    return -1;

  /*
   * The VMX capability MSRs don't exist without VMX; reading them faults.
   * pushcli() keeps us on one CPU while we look at its flag.
   */
  pushcli();
  r = mycpu()->vmx_ok;
  popcli();
  if(!r)
    return -1;

  /*
   * We need: 4-level EPT walks, write-back EPT memory type, INVEPT
   * and its single-context type (SDM Appendix A.10).
   */
  need = EPT_CAP_WALK_4 | EPT_CAP_MEMTYPE_WB | EPT_CAP_INVEPT | EPT_CAP_INVEPT_SINGLE;
  if((rdmsr(MSR_IA32_VMX_EPT_VPID_CAP) & need) != need){
    cprintf("vmx: CPU lacks required EPT features\n");
    return -1;
  }

  /* Claim a free VM slot under the lock. */
  acquire(&vms.lock);
  for(id = 0; id < NVM; id++)
    if(!vms.vm[id].used)
      break;
  if(id == NVM){
    release(&vms.lock);
    return -1;
  }
  vm = &vms.vm[id];
  /* Zero everything: null pointers (for vmfree), flushed = 0, regs = 0. */
  memset(vm, 0, sizeof(*vm));
  vm->used = 1;
  vm->owner = myproc();
  release(&vms.lock);

  vm->memsz = PGROUNDUP(memsz);
  vm->rflags = 0x2;  /* bit 1 is reserved and must be 1 */

  /*
   * The VMCS page.  Zero it: VMCS contents are undefined to software,
   * but starting from zeros keeps the revision-id word and abort
   * indicator clean (the revision id is set below).
   */
  if((vm->vmcs = kalloc()) == 0)
    goto bad;
  memset(vm->vmcs, 0, PGSIZE);

  /* The EPT PML4: must be zeroed, since zero entries mean "not present". */
  if((vm->ept = (uint64*)kalloc()) == 0)
    goto bad;
  memset(vm->ept, 0, PGSIZE);
  /*
   * EPT pointer (SDM 27.6.11): physical address of the PML4 in the
   * high bits, EPT paging-structure memory type in bits 2:0 (6 =
   * write-back), and page-walk length minus one in bits 5:3 (3 = a
   * 4-level walk).
   */
  vm->eptp = V2P(vm->ept) | EPTP_WALK_4 | EPTP_MEMTYPE_WB;

  /*
   * Guest memory: zeroed 4 KB pages, readable, writable, executable,
   * write-back cacheable.  Guest-physical address gpa maps to the
   * host page "mem".  xv6's kfree() fills freed pages with junk, so
   * we zero here; otherwise the guest would see host leftovers
   * (and a security leak).  The leaf memory type (bits 5:3) is
   * valid only in leaf entries.
   */
  for(gpa = 0; gpa < vm->memsz; gpa += PGSIZE){
    if((pte = eptwalk(vm->ept, gpa, 1)) == 0 || (mem = kalloc()) == 0)
      goto bad;
    memset(mem, 0, PGSIZE);
    *pte = V2P(mem) | EPT_RWX | EPT_MEMTYPE_WB;
  }

  /*
   * HW2: xv6 programs its local APIC and I/O APIC through memory-mapped
   * registers at these guest-physical addresses.  Back each with a zeroed
   * page of ordinary memory: writes are kept and read back, which is all
   * xv6 needs to boot.  This is not an emulation of either device;
   * interrupts are delivered by injection instead (vminject()).
   */
  /*
   * Without these pages, xv6's first access to its local APIC would hit
   * an unmapped guest-physical address and cause an EPT violation exit,
   * which runxv6 treats as fatal.
   */
  for(i = 0; i < 2; i++){
    /* Page 0 is the local APIC, page 1 the I/O APIC. */
    gpa = i == 0 ? VM_LAPIC_ADDR : VM_IOAPIC_ADDR;
    /*
     * Both addresses lie just below 4 GB, far above memsz (at most
     * VM_MAXMEM), so the loop above did not reach them: eptwalk() with
     * alloc = 1 creates the EPT tables on the way to them.
     */
    if((pte = eptwalk(vm->ept, gpa, 1)) == 0 || (mem = kalloc()) == 0)
      goto bad;
    /*
     * Zeroed, every location reads as 0 until xv6 writes it, and then
     * as the value written.  So the local APIC ID reads 0, the APIC id
     * that runxv6's MP table gives the one CPU, and the I/O APIC ID
     * reads 0, the id in the MP table's I/O APIC entry.  The
     * delivery-status bit (12) of the interrupt command register, which
     * xv6 polls after writing that register, reads back as the 0 that
     * xv6 wrote, so the poll ends at once.
     */
    memset(mem, 0, PGSIZE);
    /*
     * A real APIC page is uncached device memory.  This one is ordinary
     * write-back memory: nothing reacts to the guest's stores, so
     * caching them does no harm.
     */
    *pte = V2P(mem) | EPT_RWX | EPT_MEMTYPE_WB;
  }

  /*
   * Copy the image in, one guest page at a time.  The guest-physical
   * range is contiguous but the host pages backing it are not, so
   * translate each page through the EPT in software.
   */
  for(off = 0; off < len; off += n){
    gpa = VM_LOAD_ADDR + off;
    /* Bytes left in this guest page, capped by the bytes left to copy. */
    n = PGSIZE - gpa % PGSIZE;
    if(n > len - off)
      n = len - off;
    /* Already populated above (the size check guarantees it). */
    pte = eptwalk(vm->ept, gpa, 0);
    memmove((char*)P2V(EPT_ADDR(*pte)) + gpa % PGSIZE, image + off, n);
  }

  /*
   * Prepare the VMCS.  First write the revision identifier at the
   * start of the VMCS page (SDM 27.2), without which VMPTRLD fails.
   * VMCLEAR initializes the VMCS and puts it in the "clear" launch
   * state, which is what VMLAUNCH requires.  VMPTRLD makes it current
   * so that vmcsinit()'s VMWRITEs go to it.  pushcli() keeps us on
   * this CPU, because "current" is per-CPU state.
   */
  *(uint*)vm->vmcs = vmcs_revision;
  pushcli();
  if(!mycpu()->vmx_ok || vmclear(V2P(vm->vmcs)) < 0 || vmptrld(V2P(vm->vmcs)) < 0){
    popcli();
    goto bad;
  }
  r = vmcsinit(vm);
  /*
   * Always VMCLEAR when done, even on error, so no CPU holds the
   * VMCS cached and it can be freed or loaded elsewhere.
   */
  vmclear(V2P(vm->vmcs));
  popcli();
  if(r < 0)
    goto bad;
  return id;

bad:
  vmfree(vm);
  return -1;
  return -1;
}

/*
 * Set one guest register of VM id before (or between) runs.  reg is a
 * VMREG_* code from vmxapi.h.  Returns 0, or -1 for a bad VM or
 * register.  Called from the vmsetreg system call.  The values only
 * go into struct vm; vmrun() copies RIP, RSP and RFLAGS to the VMCS
 * and vmx_enter loads the general-purpose registers.
 */
int
vmsetreg(int id, int reg, uint64 val)
{
  struct vm *vm;

  /* HW1 part 5: write this function; see HW1.md. */
  if((vm = getvm(id)) == 0 || reg < 0 || reg >= VMREG_NREGS)
    return -1;
  switch(reg){
  case VMREG_RSP:
    vm->rsp = val;
    break;
  case VMREG_RIP:
    vm->rip = val;
    break;
  case VMREG_RFLAGS:
    /* RFLAGS bit 1 always reads as 1; VM entry checks for it. */
    vm->rflags = val | 0x2;
    break;
  default:
    /* VMREG_RAX..VMREG_R15 follow the layout of struct guestregs. */
    ((uint64*)&vm->regs)[reg] = val;
  }
  return 0;
}

/*
 * Read one guest register of VM id into *val.  reg is a VMREG_* code
 * from vmxapi.h.  Returns 0, or -1 for a bad VM or register.  Called
 * from the vmgetreg system call; the counterpart of vmsetreg().  The
 * values are those saved at the last exit, so this is meaningful
 * between vmrun() calls (for example, to complete an IN by merging new
 * data into RAX).
 */
int
vmgetreg(int id, int reg, uint64 *val)
{
  struct vm *vm;

  /* HW1 part 5: write this function; see HW1.md. */
  if((vm = getvm(id)) == 0 || reg < 0 || reg >= VMREG_NREGS)
    return -1;
  switch(reg){
  case VMREG_RSP:
    *val = vm->rsp;
    break;
  case VMREG_RIP:
    *val = vm->rip;
    break;
  case VMREG_RFLAGS:
    *val = vm->rflags;
    break;
  default:
    /* VMREG_RAX..VMREG_R15 follow the layout of struct guestregs. */
    *val = ((uint64*)&vm->regs)[reg];
  }
  return 0;
}

/* Mask for the low `size` bytes (1, 2 or 4) of an I/O access. */
static uint64
iomask(int size)
{
  return size == 1 ? 0xFF : size == 2 ? 0xFFFF : 0xFFFFFFFF;
}

/*
 * Emulate RDMSR/WRMSR.  Only IA32_EFER is supported, which the guest's
 * trampoline writes to enable long mode.  RDMSR/WRMSR pass the MSR
 * number in ECX and the 64-bit value in EDX:EAX.  Returns 0 if
 * handled, or -1 to send the exit to user space.  Called by
 * vmxhandle(); write is nonzero for WRMSR.
 */
static int
vmxmsr(struct vm *vm, int write)
{
  /* HW1 part 5: write this function; see HW1.md. */
  uint64 val;

  if((uint)vm->regs.rcx != EFER_MSR)
    return -1;
  if(write){
    val = (vm->regs.rdx << 32) | (uint)vm->regs.rax;
    /*
     * The processor sets LMA itself when the guest enables paging
     * with LME set; LMA is read-only to software, so preserve ours.
     */
    vm->efer = (val & ~(uint64)EFER_LMA) | (vm->efer & EFER_LMA);
  } else {
    /* Return the saved value; writes to EAX/EDX zero the upper halves. */
    vm->regs.rax = (uint)vm->efer;
    vm->regs.rdx = vm->efer >> 32;
  }
  return 0;
}

/*
 * Handle a VM exit.  Returns 1 to re-enter the guest, or 0 to return
 * the exit to the user program.  e holds the exit information read by
 * vmrun(), and inslen is the length of the guest instruction that
 * caused the exit (valid for exits caused by instruction execution),
 * used to skip the instruction.  Basic exit reasons are in SDM
 * Appendix C.
 */
static int
vmxhandle(struct vm *vm, struct vmexit *e, uint inslen)
{
  /* HW1 part 5: write this function; see HW1.md. */
  switch(e->reason){
  case EXIT_EXTERNAL_INTR:
    /*
     * HW2: once the host timer has ticked since vmrun() was called,
     * return to user space, so that runxv6 gets to run at least once per
     * tick: it polls for console input and injects the guest's timer
     * interrupt.  Otherwise just resume the guest.
     */
    /*
     * runxv6 is an ordinary single-threaded process: while vmrun()
     * loops in the kernel, it cannot run.  If vmrun() returned only on
     * I/O or HLT, a guest computing in a loop would get no timer
     * interrupts (no preemption, no sleep() wakeups) and no typed keys.
     * Returning on every host interrupt would also work, but would
     * cost a trip to user space each time; once per tick is enough.
     * (Each CPU's local APIC timer interrupt causes one of these exits,
     * so one comes about once per tick even in an idle host.)
     * Host scheduling does not depend on it: the timer interrupt taken
     * at popcli() in vmrun() can already make this process yield().
     *
     * ticks is advanced by CPU 0's timer interrupt (trap.c), possibly
     * just now at popcli().  It is read without tickslock: a stale value
     * only delays the return to a later exit.
     */
    if(ticks != vm->starttick)
      return 0;
    /*
     * The interrupt is still pending in the local APIC (we don't
     * acknowledge it on exit), so the host took it at popcli().
     * Nothing to do but resume the guest.
     */
    return 1;
  case EXIT_EXCEPTION_NMI:
    /*
     * This reason covers both guest exceptions (which we send to user
     * space for debugging) and NMIs, told apart by the interruption
     * type in the exit interruption-information field.
     */
    if(INTR_INFO_TYPE(e->intrinfo) == INTR_TYPE_NMI)
      return 1;  /* a host NMI; xv6 has no use for it */
  case EXIT_RDMSR:
  case EXIT_WRMSR:
    /*
     * Emulate, then advance RIP past the RDMSR/WRMSR (the processor
     * does not, since it was an exit rather than a completed
     * instruction).  Unsupported MSRs go to user space.
     */
    if(vmxmsr(vm, e->reason == EXIT_WRMSR) < 0)
      return 0;
    vm->rip += inslen;
    return 1;
  case EXIT_HLT:
    /* Skip the HLT so a later vmrun() continues after it. */
    vm->rip += inslen;
    return 0;
  case EXIT_INTR_WINDOW:
    /*
     * HW2: the guest can take an interrupt now.  Resume it; vmrun()
     * injects the pending interrupt on this entry.
     */
    /*
     * The CPU took this exit before the first instruction at which
     * RFLAGS.IF = 1 and there is no blocking by STI or MOV SS (SDM 28.2).
     * The saved RIP is that instruction, which has not run (SDM 30.3.3),
     * so RIP is not advanced.  The control itself stays set until
     * vmxinject() writes the base controls back on the next entry;
     * left on, it would exit before every instruction.  No trip to user
     * space: the kernel has everything needed to inject.
     */
    return 1;
  case EXIT_CPUID:
    /* HW2: emulate it for the guest; see vmxcpuid(). */
    vmxcpuid(vm);
    /*
     * The exit is fault-like: CPUID did not execute, and the saved RIP
     * points at it (SDM 28.1, 30.3.3).  Skip its 2 bytes (0F A2);
     * otherwise the guest would execute it again and exit forever.
     */
    vm->rip += inslen;
    return 1;
  case EXIT_IO:
    /*
     * The guest executed IN or OUT. Decode port, size, and direction (in/out)
     * from exit qualification (e->qual), record OUT data if applicable,
     * advance RIP past the instruction, and return 0 to pass to user space (runvm).
     */
    /*
     * HW2: string I/O (INS/OUTS, as in xv6's insl/outsl for the IDE
     * disk).  Bit 5 says it has a REP prefix.  vmrun() has already read
     * the guest-virtual address of the memory operand into e->io.addr.
     * runxv6 does the whole transfer at once (all RCX iterations of a
     * REP) and updates RCX and RSI or RDI, so the RIP can be advanced
     * here, as for any other I/O exit.
     */
    /*
     * Why that is right: the exit is fault-like (SDM 28.1), so no
     * iteration has run yet and RCX still holds the full count.  Once
     * runxv6 has done all of them and set RCX to 0 and RSI or RDI past
     * the buffer, the guest is in the state the CPU leaves at the end of
     * the instruction, and the next one must run.  A monitor that did
     * only part of the work would instead leave RIP alone: the CPU
     * would run the REP instruction again (exiting again) for the
     * iterations that remain.
     */
    if(e->qual & (1 << 4)){
      /* Bit 4 of the exit qualification: INS or OUTS (Table 30-5). */
      e->io.string = 1;
      e->io.rep = (e->qual >> 5) & 1;
      /*
       * A REP prefix repeats the transfer RCX times (xv6's insl and
       * outsl load RCX with the count); without one, a single unit
       * moves.  RCX is the guest's value, saved by vmx_exit.
       */
      e->io.count = e->io.rep ? vm->regs.rcx : 1;
    }
    
    e->io.port = e->qual >> 16;
    // Size encoding: 0 = 1 byte, 1 = 2 bytes, 3 = 4 bytes (adjusted via ternary)
    uint size_code = e->qual & 7;
    e->io.size = (size_code == 3 ? 4 : size_code + 1);
    e->io.in = (e->qual >> 3) & 1;

    /*
     * HW2: not for OUTS, whose data is in guest memory at e->io.addr;
     * runxv6 reads it there with vmmem().
     */
    if(!e->io.in && !e->io.string){
      // OUT instruction: record the data being sent from guest RAX
      e->io.data = vm->regs.rax & iomask(e->io.size);
    }

    vm->rip += inslen;
    return 0;
  default:
    /* Anything else (EPT violation, CPUID, triple fault, ...). */
    return 0;
  }
  return 0;
}

/*
 * Run the guest until an exit the user program must handle, and
 * describe that exit in *ue.  Returns 0, or -1 if the VM doesn't exist
 * or the process was killed.  Called from the vmrun system call.
 *
 * Invariants maintained by every iteration of the loop:
 *  - interrupts are off (pushcli) while the VMCS is current, so the
 *    process stays on one CPU;
 *  - the host state is rewritten before every entry.
 */
int
vmrun(int id, struct vmexit *ue)
{
  struct vm *vm;
  struct vmexit e;
  uint64 reason, entryctl;
  uint inslen;
  int c, r;

  if((vm = getvm(id)) == 0)
    return -1;
  /*
   * HW2: once per call, not per entry: vmxhandle() returns to user
   * space at the first external-interrupt exit after ticks moves on.
   */
  vm->starttick = ticks;

  for(;;){
    /* Check for kill between guest runs, since the guest may spin. */
    if(myproc()->killed)
      return -1;
    memset(&e, 0, sizeof(e));
    inslen = 0;

    /*
     * Disable interrupts: from VMPTRLD until VMCLEAR the VMCS is
     * bound to this CPU, so we must not be rescheduled elsewhere.
     */
    pushcli();
    c = cpuid();
    if(!cpus[c].vmx_ok || vmptrld(V2P(vm->vmcs)) < 0){
      popcli();
      return -1;
    }
    /*
     * Guest-physical translations are cached per CPU and tagged by
     * EPTP.  Flush any left from an earlier VM whose EPT used the same
     * page, the first time this VM runs on this CPU.
     * (SDM 31.4.3.4: software must INVEPT when it changes mappings or
     * reuses an EPT root.)  One bit per CPU records that we did so.
     */
    if(!(vm->flushed & (1 << c))){
      invept(INVEPT_SINGLE_CONTEXT, vm->eptp);
      vm->flushed |= 1 << c;
    }
    /* Host state: CPU- and process-specific, so rewrite it every time. */
    vmxhoststate();
    /* Guest state that changes outside the guest: copy into the VMCS. */
    vmwrite(GUEST_RIP, vm->rip);
    vmwrite(GUEST_RSP, vm->rsp);
    vmwrite(GUEST_RFLAGS, vm->rflags);
    vmwrite(GUEST_IA32_EFER, vm->efer);
    /*
     * "IA-32e mode guest" must match EFER.LMA, which the guest sets
     * by enabling paging with EFER.LME = 1.  (VM-entry checks, SDM
     * 29.3.1.1.)  So recompute the control from the saved EFER on
     * every entry: clear the bit, then set it if LMA is on.
     */
    entryctl = vmread(VM_ENTRY_CONTROLS) & ~(uint64)ENTRY_IA32E_MODE_GUEST;
    if(vm->efer & EFER_LMA)
      entryctl |= ENTRY_IA32E_MODE_GUEST;
    vmwrite(VM_ENTRY_CONTROLS, entryctl);
    /*
     * HW2: set up event injection last, right before the entry, with
     * the VMCS current and interrupts off.  It depends on the RFLAGS
     * written above, and on anything vminject() queued since the last
     * entry.
     */
    vmxinject(vm);

    /*
     * Enter the guest (vmxasm.S).  The second argument is "launched":
     * 0 means VMLAUNCH.  Because we VMCLEAR after every exit, the VMCS
     * is always in the clear state here, so we never use VMRESUME.
     * Returns 0 after a VM exit, or -1 if the entry instruction itself
     * failed (invalid controls or host/guest state).
     */
    r = vmx_enter(&vm->regs, 0);

    /*
     * Back in the host.  The VMCS is still current on this CPU, so
     * read everything we need now, before VMCLEAR.
     */
    if(r < 0){
      /* VMLAUNCH failed: report the VM-instruction error (SDM 33.4). */
      e.reason = EXIT_VMFAIL;
      e.error = vmread(VM_INSTRUCTION_ERROR);
      e.rip = vm->rip;
    } else {
      /*
       * Exit reason: bits 15:0 are the basic reason, and bit 31 is
       * set if this was a failed VM entry (SDM 30.2.1), for example
       * invalid guest state.
       */
      reason = vmread(VM_EXIT_REASON);
      e.reason = reason & 0xFFFF;
      e.entryfail = (reason & EXIT_REASON_ENTRY_FAILURE) != 0;
      /* Extra detail whose meaning depends on the exit reason. */
      e.qual = vmread(EXIT_QUALIFICATION);
      e.intrinfo = vmread(VM_EXIT_INTR_INFO);
      e.intrerr = vmread(VM_EXIT_INTR_ERROR_CODE);
      /* Faulting guest-physical address, for EPT violations. */
      e.gpa = vmread(GUEST_PHYSICAL_ADDRESS);
      /* Length of the exiting instruction, to skip it. */
      inslen = vmread(VM_EXIT_INSTRUCTION_LEN);
      /* Save the guest state the processor stored in the VMCS. */
      vm->rip = vmread(GUEST_RIP);
      vm->rsp = vmread(GUEST_RSP);
      vm->rflags = vmread(GUEST_RFLAGS);
      /* Saved because of EXIT_SAVE_IA32_EFER; picks up a new LMA. */
      vm->efer = vmread(GUEST_IA32_EFER);
      e.rip = vm->rip;
      /* HW2: state for vmmem(), interrupt injection and string I/O. */
      /*
       * The guest's own control registers, as the exit saved them (SDM
       * 30.3.1): the real values, not the read shadows (GUEST_CR4 has
       * VMXE set).  vmmem() runs after vmrun() has VMCLEARed the VMCS,
       * when VMREAD is impossible, so keep copies.
       */
      vm->cr0 = vmread(GUEST_CR0);
      vm->cr3 = vmread(GUEST_CR3);
      vm->cr4 = vmread(GUEST_CR4);
      /*
       * STI and MOV SS blocking at the time of the exit (SDM 30.3.4),
       * for vmxinject() on the next entry.
       */
      vm->intrstate = vmread(GUEST_INTERRUPTIBILITY_INFO);
      /*
       * The original-event identification.  Read it after every exit,
       * before VMCLEAR: the next exit overwrites it, and a valid event
       * not re-injected is lost (see vmxinject()).
       */
      vm->idtvec = vmread(IDT_VECTORING_INFO);
      /*
       * The error code and instruction length mean something only for
       * a valid event (SDM 30.2.4): the error code if bit 11 is set,
       * the length for software events.  For an exit during delivery
       * of a software interrupt or exception, the VM-exit instruction
       * length is that of the INT instruction (SDM 30.2.5).
       */
      if(vm->idtvec & INTR_INFO_VALID){
        vm->idterr = vmread(IDT_VECTORING_ERROR_CODE);
        vm->idtlen = inslen;
      }
      /*
       * For INS and OUTS (bit 4 of the qualification), the CPU saves the
       * linear address of the memory operand: the ES base plus RDI for
       * INS, the DS (or override) base plus RSI for OUTS (SDM 30.2.1).
       * xv6 runs in 64-bit mode, where those bases are 0, so it is RDI
       * or RSI itself.  For other exits the field is not meaningful.
       */
      if(e.reason == EXIT_IO && (e.qual & (1 << 4)))
        e.io.addr = vmread(GUEST_LINEAR_ADDRESS);
    }
    /* Release the VMCS and turn interrupts back on (HW1 part 5, Step 8). */
    vmclear(V2P(vm->vmcs));
    popcli();  /* a pending host interrupt is delivered here */

    /*
     * Failed entries and VMLAUNCH failures always go to user space.
     * Otherwise vmxhandle() decides; returning 1 loops to re-enter.
     */
    if(e.reason == EXIT_VMFAIL || e.entryfail || !vmxhandle(vm, &e, inslen))
      break;
  }
  /* Report the exit that ended the loop to the user program. */
  *ue = e;
  return 0;
}

/*
 * Free the VMs of a process that is exiting.  Called from exit() in
 * proc.c.  The process cannot be inside vmrun(), so no VMCS is
 * current, as vmfree() requires.
 */
void
vmxfreeproc(struct proc *p)
{
  int id;

  for(id = 0; id < NVM; id++)
    if(vms.vm[id].used && vms.vm[id].owner == p)
      vmfree(&vms.vm[id]);
}

/* ---------------------------------------------------------------- */
/* HW2                                                              */
/* ---------------------------------------------------------------- */

/*
 * HW2. Translate a guest-physical address to the kernel address of the
 * host memory behind it, through the EPT.  Returns 0 if the EPT does not
 * map it.
 */
static char*
gpa2kva(struct vm *vm, uint64 gpa)
{
  /* HW2 Part 2: paste Step 2 of HW2.md. */
  uint64 *pte;

  /*
   * Walk the EPT in software, as the CPU does for every guest access.
   * alloc = 0: never create tables; eptwalk() returns 0 when a table
   * on the way is missing (gpa is above memsz and is not an APIC page).
   * A leaf entry may exist but be empty, if its page table was created
   * for a neighboring page; no R/W/X bit means "not present".
   */
  if((pte = eptwalk(vm->ept, gpa, 0)) == 0 || !(*pte & EPT_RWX))
    return 0;
  /*
   * EPT_ADDR() keeps the host-physical address of the 4 KB page (bits
   * 51:12), dropping the permission and memory-type bits; P2V() turns it
   * into the kernel's mapping of that page, and the low 12 bits of gpa
   * are the offset in it.  The result is good only up to the end of
   * this page: the next guest page may be anywhere in host memory.
   */
  return (char*)P2V(EPT_ADDR(*pte)) + gpa % PGSIZE;
}

/*
 * HW2. Translate a guest-virtual address to a guest-physical one, the way
 * the guest's MMU would: walk the guest's own page tables, which live in
 * guest-physical memory, starting at the guest's CR3 (saved at the last
 * exit).  With paging off, the two addresses are the same.  Handles
 * 4-level (IA-32e) paging with 4 KB, 2 MB and 1 GB pages (SDM Vol. 3A,
 * 5.5).  Returns -1 if the address is not mapped.
 */
static int
gva2gpa(struct vm *vm, uint64 gva, uint64 *gpa)
{
  uint64 table, e, size;
  uint64 *p;
  int level;

  /* HW2 Part 2: write this function; see HW2.md. */

  // 1. Paging off (CR0.PG = 0): no translation
  if(!(vm->cr0 & CR0_PG)) {
    *gpa = gva;
    return 0;
  }

  // 2. Paging on, but not in long mode (EFER.LMA = 0)
  if(!(vm->efer & EFER_LMA))
    return -1;

  // 3. Paging on and long mode: 4-level paging walk
  table = vm->cr3 & 0x000FFFFFFFFFF000ULL;

  for(level = 3; level >= 0; level--){
    uint64 index = (gva >> (12 + 9 * level)) & 0x1FF;
    uint64 entry_gpa = table + index * 8;

    p = (uint64*) gpa2kva(vm, entry_gpa);
    if(p == 0)
      return -1;

    e = *p;

    // Check present bit (bit 0)
    if(!(e & 1))
      return -1;

    // Check large page PS bit (bit 7) at level 2 (PDPT, 1 GB) and level 1 (PD, 2 MB)
    if((level == 2 || level == 1) && (e & 0x80)){
      size = 1ULL << (12 + 9 * level);
      *gpa = (e & 0x000FFFFFFFFFF000ULL & ~(size - 1)) | (gva & (size - 1));
      return 0;
    }

    // Leaf PT entry at level 0
    if(level == 0){
      *gpa = (e & 0x000FFFFFFFFFF000ULL) | (gva & 0xFFFULL);
      return 0;
    }

    // Descend to next table level
    table = e & 0x000FFFFFFFFFF000ULL;
  }

  return -1;
}

/*
 * HW2. Copy len bytes between buf (in the kernel's address space) and
 * the guest's memory at addr: into the guest if flags has VMMEM_WRITE,
 * out of it otherwise.  With VMMEM_VIRT, addr is guest-virtual and is
 * translated page by page through the guest's page tables; otherwise it
 * is guest-physical.  Returns len, or -1 if some page is not mapped.
 * Called from the vmmem system call; runxv6 uses it to load the guest
 * kernel, to build the MP tables, and to emulate string I/O.
 */
int
vmmem(int id, uint64 addr, char *buf, int len, int flags)
{
  struct vm *vm;
  uint64 gpa;
  char *k;
  int n, off;

  /* HW2 Part 2: paste Steps 4 and 5 of HW2.md. */

  /*
   * Only the owner may touch the VM's memory.  The guest is not running
   * now: xv6 processes have one thread, and this one is in a system
   * call, not in vmrun().  buf is the caller's user buffer, which
   * sys_vmmem() checked with argptr(); the kernel can use it directly
   * because it runs on the process's page table.
   */
  if((vm = getvm(id)) == 0 || len < 0)
    return -1;

  /*
   * One page per iteration.  Contiguous guest addresses need not be
   * contiguous in host memory: each 4 KB guest-physical page is its own
   * kalloc() page, and consecutive guest-virtual pages may map to
   * unrelated guest-physical ones.  So translate again at every page
   * boundary.  Even inside a 2 MB or 1 GB guest page, the EPT maps
   * 4 KB pages, so the copy still stops at each 4 KB boundary.
   */
  for(off = 0; off < len; off += n){
    if(flags & VMMEM_VIRT){
      /* Through the guest's page tables, as the guest's MMU would. */
      if(gva2gpa(vm, addr + off, &gpa) < 0)
        return -1;
    } else {
      gpa = addr + off;
    }
    /* Then through the EPT to the host page; 0 if outside the guest. */
    if((k = gpa2kva(vm, gpa)) == 0)
      return -1;
    /* Stay within one guest page: the next one may be elsewhere. */
    /*
     * Translation keeps the low 12 bits, so the page offset of addr +
     * off is also that of gpa and of k.
     */
    n = PGSIZE - (addr + off) % PGSIZE;
    if(n > len - off)
      n = len - off;
    /*
     * A failure on a later page returns -1 with the earlier pages
     * already copied; runxv6 treats any failure as fatal anyway.
     */
    if(flags & VMMEM_WRITE)
      memmove(k, buf + off, n);
    else
      memmove(buf + off, k, n);
  }
  return len;
}

/*
 * HW2. Ask for external interrupt `vector` (32-255) to be injected into
 * the guest.  The interrupt stays pending until the guest can take it;
 * vmrun() injects it on a later VM entry.  Returns 0, or -1 for a bad VM
 * or vector.  Called from the vminject system call.
 */
int
vminject(int id, int vector)
{
  struct vm *vm;
  /*
   * Vectors 0-31 are reserved by the architecture, for exceptions and
   * the NMI (SDM 13.8.3); the guest's IDT handles them as such, so an
   * external interrupt there would be taken for an exception.  Vectors
   * have 8 bits, so 255 is the largest.
   */
  if((vm = getvm(id)) == 0 || vector < 32 || vector > 255)
    return -1;
  /*
   * Only record the request: the guest is not running (the owner, the
   * only caller, is in this system call, not in vmrun()), so no VMCS is
   * current and nothing can be injected now.  vmxinject() picks it up
   * on the next entry.  No lock is needed: only the owner's one thread
   * reads or writes pending.
   */
  vm->pending[vector / 64] |= 1ULL << (vector % 64);
  return 0;
}

/*
 * The highest pending vector, or -1 if none.  A local APIC also delivers
 * the highest-priority pending interrupt first, and an interrupt's
 * priority is its vector: the higher the vector, the higher the priority
 * (SDM 13.8.3, "Interrupt, Task, and Processor Priority").  We have no
 * task priority or in-service register, so this is all of our priority.
 */
static int
nextpending(struct vm *vm)
{
  int i, b;

  /*
   * Scan from the top: word 3 holds vectors 192-255, word 0 vectors
   * 0-63.  Skip empty words, then look for the highest set bit.
   */
  for(i = 3; i >= 0; i--)
    if(vm->pending[i])
      for(b = 63; b >= 0; b--)
        if(vm->pending[i] & (1ULL << b))
          return 64*i + b;  /* bit b of word i is vector 64*i + b */
  return -1;
}

/*
 * HW2. Emulate CPUID, which always causes a VM exit (SDM 28.1.2).  Run
 * the real instruction with the guest's EAX (leaf) and ECX (subleaf),
 * hide VMX from the guest (this hypervisor does not support nested
 * virtualization, so the guest's own vmxinit() prints "no VMX
 * support"), and return the result in the guest's registers.  Writing a
 * 32-bit register zero-extends into the 64-bit one, so the upper halves
 * of RAX..RDX become 0, as on real hardware.
 */
static void
vmxcpuid(struct vm *vm)
{
  /* HW2 Part 3: write this function; see HW2.md. */
  uint leaf = vm->regs.rax; // Save the requested leaf first!
  uint eax = leaf;
  uint ecx = vm->regs.rcx;
  uint ebx, edx;

  asm volatile("cpuid"
               : "=a" (eax), "=b" (ebx), "=c" (ecx), "=d" (edx)
               : "a" (eax), "c" (ecx));

  if(leaf == 1)
    ecx &= ~CPUID1_ECX_VMX;

  vm->regs.rax = eax;
  vm->regs.rbx = ebx;
  vm->regs.rcx = ecx;
  vm->regs.rdx = edx;
}

/*
 * HW2. Decide what to inject into the guest on this VM entry; the VMCS
 * must be current.  Event injection works through the VM-entry
 * interruption-information field: the CPU delivers the event through
 * the guest's IDT as part of VM entry (SDM 29.6).
 *
 *  - If the last exit happened while the CPU was delivering an event to
 *    the guest (IDT-vectoring information valid: an interrupt we
 *    injected, a guest exception, an INT $64 system call), that event
 *    was not delivered.  Inject it again, with its error code and, for a
 *    software event, its instruction length (SDM 30.2.4, 29.6.1).
 *  - Otherwise, if an external interrupt is pending and the guest can
 *    take it now (RFLAGS.IF = 1 and no blocking by STI or MOV SS),
 *    inject the highest pending vector.
 *  - If one is pending but the guest cannot take it yet, turn on
 *    interrupt-window exiting: the CPU exits (EXIT_INTR_WINDOW) as soon
 *    as the guest can, and the next entry injects it.
 */
static void
vmxinject(struct vm *vm)
{
  /* HW2 Part 4: write this function; see HW2.md. */
  uint64 cpuctl = vm->cpuctl;
  uint64 intrinfo = 0;
  uint64 error = 0;
  uint64 inslen = 0;
  int vec;

  // Rule 1: Re-inject an event whose delivery the last exit interrupted.
  if(vm->idtvec & INTR_INFO_VALID){
    intrinfo = vm->idtvec & ~0x1000ULL; // clear bit 12 (reserved in injected, undefined in original)
    if(vm->idtvec & INTR_INFO_ERROR_VALID){
      error = vm->idterr;
    }
    uint type = (vm->idtvec >> 8) & 7;
    if(type >= 4 && type <= 6){ // software interrupt / exception (types 4, 5, 6)
      inslen = vm->idtlen;
    }
    vm->idtvec = 0; // consume the saved IDT-vectoring info
  } else {
    // Rule 2: Otherwise, inject the highest pending vector, if the guest can take it now.
    int can_take = (vm->rflags & FL_IF) &&
                   !(vm->intrstate & (INTERRUPTIBILITY_STI | INTERRUPTIBILITY_MOVSS));

    if(can_take && (vec = nextpending(vm)) >= 0){
      intrinfo = vec | (INTR_TYPE_EXT_INTR << 8) | INTR_INFO_VALID;
      vm->pending[vec / 64] &= ~(1ULL << (vec % 64)); // clear the vector bit in the pending array
    }
  }

  // Rule 3: Ask for an interrupt-window exit whenever an interrupt is still pending.
  if(nextpending(vm) >= 0){
    cpuctl |= CPU_INTR_WINDOW_EXITING;
  }

  // Rule 4: Write both fields (and error code / instruction length) on every entry.
  vmwrite(VM_ENTRY_EXCEPTION_ERROR_CODE, error);
  vmwrite(VM_ENTRY_INSTRUCTION_LEN, inslen);
  vmwrite(VM_ENTRY_INTR_INFO_FIELD, intrinfo);
  vmwrite(CPU_BASED_VM_EXEC_CONTROL, cpuctl);
}
