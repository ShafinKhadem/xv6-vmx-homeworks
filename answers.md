# HW1 answers

Fill in this file and hand it in with your code. Replace each
`(your answer)` with two or three sentences. Keep the question numbers
(part.question), and do not delete the questions.

- **Name:** Nafiur Rahman Khadem
- **Machine and environment you tested on** (CADE lab machine with QEMU, or Bochs): CADE lab machine lab1-18 with QEMU
- **How far did you get?** (for example "all six parts work", or "stuck in part 4, block B"):


## Part 1: Entering VMX operation

### Question 1.1

> In Step 1, why does the function `return` when VMX is missing instead
> of calling `panic()`?

**Answer:** We want host xv6 to remain functional even if the CPU does not support VMX. If we called `panic()`, it would halt the system, which is not desirable for a host OS that should continue to operate normally even without virtualization support.

### Question 1.2

> In Step 2, on most machines the firmware has already enabled and
> locked VMX. Why does the code still handle the unlocked case instead
> of just failing?

**Answer:** Handling the unlocked case ensures that if the firmware has left it unlocked, the hypervisor can safely configure and lock it itself rather than failing startup unnecessarily.

### Question 1.3

> In Step 3, what would happen if we skipped `lcr4(cr4)` and went
> straight to `VMXON`?

**Answer:** If we skipped updating CR4 to set the VMX Enable bit (CR4.VMXE) and went straight to executing VMXON, the processor would throw an invalid-opcode exception. Intel VMX architecture dictates that execution of VMX instructions (including VMXON) requires CR4.VMXE to be explicitly set to 1; otherwise, the hardware treats the instruction as unsupported or illegal.

### Question 1.4

> In Step 4, why does each CPU need its own VMXON region? What could go
> wrong if all CPUs shared one?

**Answer:** Each physical CPU core must have its own distinct VMXON region because the CPU hardware uses the physical address pointer passed to the VMXON instruction to track per-core root-mode execution state, context, and operational life cycles internally. If multiple CPUs shared a single VMXON region, concurrent executions, state updates, and tracking data structures across cores would corrupt each other, leading to hardware check failures, undefined CPU behavior, or immediate VMX root-mode corruption.

## Part 2: Creating a VM, its memory, and the EPT

### Question 2.1

> An ordinary x86-64 page table translates virtual addresses to physical
> addresses. What does the EPT translate, and who controls it? What
> would go wrong if the hypervisor gave the guest direct access to the
> host's physical memory instead?

**Answer:** The Extended Page Table (EPT) translates Guest Physical Addresses (GPA) to Host Physical Addresses (HPA), and it is fully controlled by the hypervisor running in VMX root mode. If the hypervisor gave the guest direct access to host physical memory, the guest could read or overwrite host kernel memory and data belonging to other virtual machines, destroying system isolation and security.

### Question 2.2

> In Step B7 we zero every page of guest memory, and in `eptwalk()` we
> zero every new table. These are two different reasons to zero. State
> each, and say what the guest or the CPU would see if we skipped it.

**Answer:** Guest memory is zeroed to provide a clean, deterministic initial state; if skipped, the guest would see random stale kernel heap data as its initial RAM. Intermediate EPT tables are zeroed so that uninitialized entries default to non-present; if skipped, stale junk bits in newly allocated table pages would be interpreted by the CPU as valid EPT entries, causing unpredictable memory corruption or invalid mappings.

### Question 2.3

> In Step B8, why does `vmcreate()` copy the image page by page through
> `eptwalk()`, instead of one `memmove` of `len` bytes to the guest's
> first page?

**Answer:** Guest physical memory is allocated page-by-page from non-contiguous host physical frames, whereas a single memmove requires a contiguous buffer. Walking the EPT via eptwalk() allows the hypervisor to translate and write each guest page individually to its corresponding host physical page allocation.

### Question 2.4

> An EPT entry is "present" if any of R, W or X is set, not if one
> particular bit is set. A common bug is to test only bit 0. Name one
> kind of entry that this bug would treat as missing but that the CPU
> treats as valid (hint: see Appendix A.10 for execute-only support), and
> say why our code never creates such an entry.

**Answer:** An execute-only page table entry (where only the execute permission bit is set, leaving bit 0 as zero) would be incorrectly treated as missing by a check on bit 0 alone. Our code never creates such entries because the hypervisor explicitly grants full read, write, and execute permissions together for all valid guest pages.

## Part 3: The VMCS, describing the guest and the host

### Question 3.1

> In `adjustctl()`, why is it enough to compute
> `(want | low) & high`? What does the function do in the case where
> `want` has a bit that `high` has cleared, and why is returning an error
> better than silently dropping the bit?

**Answer:** `(want | low) & high` ensures that all processor-required mandatory bits (low) are set, optional requested bits (want) are included if supported, and any bits unsupported by the hardware (high) are cleared. When want requests a bit that high has cleared (meaning the hardware does not support that feature), the function detects the mismatch and returns -1 (error).

### Question 3.2

> The exception bitmap is all ones. If it were 0, what would happen to a
> page fault in the guest, step by step, given that the guest's IDTR limit
> is 0? Why is the all-ones setting more useful to someone debugging a
> guest?

**Answer:** If the exception bitmap were 0, a page fault in the guest would be handled natively by the guest's IDTR; however, because the guest's IDTR limit is 0, attempting to look up any interrupt descriptor results in a CPU general protection fault that crashes the VM. Setting the exception bitmap to all ones intercepts page faults and other exceptions immediately, causing a VM exit that allows the hypervisor or debugger to inspect guest registers and state.

### Question 3.3

> Why must "enable EPT" be 1 whenever "unrestricted guest" is 1? Think
> about what the CPU does with a guest linear address when `CR0.PG = 0`
> (SDM 28.6).

**Answer:** Unrestricted guest mode allows a VM to execute in real mode or protected mode with paging disabled, where addresses generated by the CPU are physical rather than virtual. Without EPT enabled, the processor cannot translate or sandbox physical memory references for unpaged guest execution modes, so Intel VMX architecture strictly requires EPT to be active whenever unrestricted guest mode is enabled.

### Question 3.4

> The real `CR4` in the VMCS has `VMXE` = 1 but the guest reads it as 0.
> Which two VMCS fields make that work? What happens if the guest tries to
> set `CR4.VMXE` to 1, and why do we not let it?

**Answer:** The CR4 read shadow and CR4 mask VMCS fields allow the hypervisor to maintain VMXE = 1 in hardware while letting the guest read it as 0. If the guest attempts to set CR4.VMXE to 1, it triggers a VM exit because the bit is masked in the CR4 mask, and the hypervisor prevents it to ensure the guest cannot interfere with the host's VMX root-mode operation or execute unauthorized VMX instructions.

## Part 4: Entering and leaving the guest

### Question 4.1

> `struct guestregs` has no `rsp` field. Why can the guest's stack
> pointer not be handled the way the other registers are? Where does the
> CPU keep it instead, and what would go wrong if `vmx_exit` tried to
> store `%rsp` into `*regs` like the others?

**Answer:** The guest's stack pointer cannot be handled like general-purpose registers because the CPU automatically loads and saves RSP through the VMCS (Guest-State Area) on every VM entry and exit. If `vmx_exit` tried to store the host's `%rsp` into `*regs`, it would overwrite the structure with the host kernel's stack pointer instead of the guest's stack pointer.

### Question 4.2

> `HOST_RIP` is written once, in `vmcsinit()`, but `HOST_RSP` is written
> in `vmx_enter` on every entry. What makes one constant and the other
> not? Describe a concrete situation in which the `HOST_RSP` written by
> a previous entry would be wrong.

**Answer:** 1. `HOST_RIP` is constant because `vmx_exit` is a fixed landing pad function whose address never changes, whereas `HOST_RSP` changes because every process or system call entering `vmx_enter` operates on a different kernel stack frame. If `HOST_RSP` were static, a subsequent VM exit would land on an old or freed stack frame from a previous process execution, causing immediate kernel stack corruption.

### Question 4.3

> `vmrun()` always calls `vmx_enter(&vm->regs, 0)`, and so always uses
> `VMLAUNCH`. Which instruction clears the launch state, and where does
> `vmrun()` execute it? What would the VM-instruction error be if the
> code passed `launched = 1` on the first entry?

**Answer:** The launch state is cleared by the `VMCLEAR` instruction, which `vmrun()` executes before launching the guest to reset its status in the VMCS. If `launched = 1` were passed on the first entry after a clear, the instruction would fail with a VM-instruction error indicating that the VMCS is in a "clear" state (specifically, `VMfailValid` with error number 7: VMLAUNCH with clear VMCS).

### Question 4.4

> `vmxhoststate()` is called before every entry, not once. Name two
> fields it writes that can differ between two calls to `vmrun()`, and
> say what is different (CPU, process, or both) for each. What would
> happen at the next VM exit if the field kept the old value?

**Answer:** `vmxhoststate()` updates fields like `HOST_CR3` (referencing the active page table) and kernel stack pointers, which can differ between different user processes or kernel threads. If these fields retained their old values from a previous execution, the CPU would restore stale page tables or mismatched stack references upon VM exit, causing an immediate host page fault or kernel crash.

## Part 5: Running the guest, the vmrun loop and exit handling

### Question 5.1

> In Step 8, `vmclear()` must come before `popcli()`. Describe a
> concrete sequence of events, with two CPUs, in which the opposite
> order corrupts the VMCS. Which sentence of SDM 27.11.1 do you rely on?

**Answer:** If `popcli()` runs first, a timer interrupt can preempt the process before `vmclear()` executes, causing the scheduler to reschedule `runvm` onto CPU 1 while CPU 0 still holds the active VMCS in its internal hardware cache. CPU 1 will then execute `vmptrld()` on a VMCS that is active on CPU 0.

### Question 5.2

> We pass `launched = 0` to `vmx_enter` on every entry, so we always use
> `VMLAUNCH`. What would the program have to do differently if we kept
> the VMCS loaded between exits and used `VMRESUME` instead? What would
> we give up?

**Answer:** To use `VMRESUME`, the hypervisor would need to track the launch state per vCPU and avoid calling `vmclear()` after every exit, passing `launched = 1` on subsequent entries. In doing so, we would give up the ability to easily migrate vCPUs across different physical CPUs during context switches without explicit inter-processor synchronization to flush and clear the VMCS on the old core.

### Question 5.3

> On an external-interrupt exit, `vmxhandle()` does nothing but return 1,
> yet the interrupt is handled by the host before the guest runs again.
> Where and when exactly does the host handle it? What would change if
> the exit control "acknowledge interrupt on exit" were set?

**Answer:** The host handles the pending interrupt when `popcli()` re-enables host interrupts in `vmrun()`, causing the hardware CPU to vector through the host IDT. If "acknowledge interrupt on exit" were set, the CPU hardware would acknowledge the interrupt and clear it from the Local APIC during the exit transition itself, placing the vector directly into the VM-exit interruption-information field rather than leaving it pending for host IDT dispatching.

### Question 5.4

> The `WRMSR` exit and the `OUT` exit are both followed by
> `vm->rip += inslen`. What would happen if the code used a fixed
> length (for instance 2) instead? Name one instruction in `helloguestasm.S`
> or `helloguest.c` that shows the problem.

**Answer:** Using a fixed length would resume the guest in the middle of a multi-byte instruction or skip bytes of subsequent instructions whenever the actual instruction length differs, causing invalid opcode faults or silent execution corruption. For example, `outb %0, %1` (used in `helloguest.c`'s `outb()`) is a 1-byte instruction, so advancing RIP by a fixed length of 2 would jump past the next instruction boundary and corrupt guest execution.

## Part 6: The other half: the monitor (runvm) and the guest

### Question 6.1

> In `doio()`, why does an `IN` need the monitor to write the guest's
> RAX with `vmsetreg()`, instead of `doio()` just returning a value?
> And why does `completein()` read RAX with `vmgetreg()` for a 1-byte
> `IN` but not for a 4-byte one?

**Answer:** `doio()` needs the monitor to update the guest's register via `vmsetreg()` because the hypervisor kernel steps `RIP` past the `IN` instruction and exits to `runvm` without completing the hardware operation or modifying guest registers. `completein()` reads `RAX` via `vmgetreg()` for 1-byte and 2-byte instructions to preserve the upper bytes of the register per x86-64 partial-write semantics, whereas a 4-byte write automatically zero-extends into the upper 32 bits.

### Question 6.2

> `helloguest.ld` links the guest at `0x100000`. Suppose you change it
> to `0x200000` but leave `VM_LOAD_ADDR` alone. Name two things in the
> guest that will go wrong and say why. (Look at the page tables, the
> `gdtdesc`, and where the first instruction is.)

**Answer:** First, the static page table would still reference the original link addresses at `0x100000`, causing the guest to attempt paging translations against unmapped or incorrect physical memory. Second, the entry point of the binary would be loaded at `0x200000`, but the CPU would fetch instructions from `VM_LOAD_ADDR` (`0x100000`), immediately executing uninitialized or zeroed memory.

### Question 6.3

> The guest in Step 8 sets `CR4.PAE` before `CR0.PG`. What happens if
> you swap the order of these steps? Then, for the Checkpoint's
> `runvm helloguest 1` experiment: which message do you get, and which
> check in the kernel produces it?

**Answer:** Swapping the order and enabling paging before enabling PAE violates long-mode/PAE structural requirements, causing a VM entry failure or invalid guest state exception. In the Checkpoint experiment, this triggers a failed VM entry, returning an error message handled by the kernel's VMLAUNCH failure checking path.

### Question 6.4

> Each `OUT` in the guest causes a VM exit, a trip through the kernel,
> and a return to `runvm`, which calls `write()`. Why did the design
> put the serial port in `runvm` and not in the kernel? What would you
> gain, and what would you lose, by emulating it inside the kernel?

**Answer:** The serial port emulation was placed in `runvm` to keep the kernel hypervisor component minimal and modular, acting as a direct analogy to QEMU and KVM. Emulating it inside the kernel would gain execution speed by avoiding user-space transitions on every character output, but would lose flexibility, security isolation, and the ability to easily interface with host file descriptors and standard I/O streams.
