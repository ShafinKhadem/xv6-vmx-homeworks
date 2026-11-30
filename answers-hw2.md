# HW2 answers

Fill in this file and hand it in with your code (your HW1 answers stay
in answers.md). Replace each
`(your answer)` with two or three sentences. Keep the question numbers
(part.question), and do not delete the questions.

- **Name:** Nafiur Rahman Khadem
- **Machine and environment you tested on** (CADE lab machine with QEMU, or Bochs): CADE lab machine lab1-18 with QEMU
- **How far did you get?** (for example "the guest boots to a shell", or "stuck in part 4"):


## Part 1: The host side: what changes in xv6 itself

### Question 1.1

> What is the largest file, in blocks and in bytes, that xv6 can hold with the layout of Step 4? How many disk blocks does `xv6fs.img` (1,024,000 bytes) occupy as a file in `fs.img`, counting its pointer blocks? How large could a file be if `BSIZE` were 1024 bytes instead of 512?

**Answer:** With 12 direct blocks, 1 singly-indirect block, and 1 doubly-indirect block, a block size of 512 bytes, and 4-byte pointers (128 pointers per block), the maximum file size is $12 + 128 + 128^2 = 16,524$ blocks, which equals 8,460,288 bytes ($16,524 \times 512$). xv6fs.img (1,024,000 bytes) occupies 2,000 data blocks plus 17 pointer blocks (1 singly-indirect, 1 doubly-indirect, and 15 second-level blocks), totaling 2,017 blocks. If BSIZE were 1024 bytes, with 256 pointers per block, the capacity would be $12 + 256 + 256^2 = 65,804$ blocks, yielding 67,383,296 bytes (~64.3 MiB).

### Question 1.2

> Suppose someone changes `GUESTMEM` in `runxv6.c` to 16 MB and forgets the Makefile. What happens when the guest boots, at about which guest-physical address, and why? What happens in the opposite case (`GUESTMEM` 64 MB, `PHYSTOP` still 32 MB)?

**Answer:** If GUESTMEM is changed to 16 MB without rebuilding the Makefile or updating the guest kernel configuration, the guest may initially boot but will fail when it tries to access physical memory at or above 16 MB, because PHYSTOP still indicates 32 MB and the corresponding guest-physical memory is not backed by the hypervisor, causing an EPT violation or invalid guest-memory access. In the opposite case where GUESTMEM is 64 MB but PHYSTOP remains 32 MB, the hypervisor allocates 64 MB of physical memory, but the xv6 guest kernel only recognizes and manages the lower 32 MB, leaving the upper 32 MB unused and wasted.

### Question 1.3

> `runxv6` must pass your keystrokes to the guest while it keeps the guest running. Explain why it needs *both* `fdready()` and `consraw()`: what would go wrong with `fdready()` alone (console still in line mode), and what would go wrong with `consraw()` alone (no `fdready()`)?

**Answer:** Using fdready() alone leaves the terminal console in line mode, meaning standard line buffering delays input until the user presses Enter, breaking real-time interactive shell commands. Conversely, using consraw() alone without fdready() causes the hypervisor monitor to block indefinitely on reading input when no input is available, freezing the main vCPU execution loop.

### Question 1.4

> Why did we turn `addrs[12]` into a doubly-indirect block instead of adding a 14th address to the inode? Give one advantage the classic 11 direct + singly-indirect + doubly-indirect layout has over ours, and explain why the difference matters little in practice.

**Answer:** Converting addrs[12] into a doubly-indirect block increases file capacity without changing the fixed-size inode structure, whereas adding a 14th address would change the inode layout. The classic layout (with more direct blocks) provides the advantage of making small files faster and simpler by avoiding extra pointer-block lookup overhead for any file fitting within those direct thresholds. However, this difference matters little in practice because it affects only a narrow range of small file sizes, and pointer blocks are typically cached in memory.

### Question 1.5

> The Makefile builds the guest kernel's objects in `guest/` instead of next to the host kernel's. Describe what could go wrong, step by step, if both kernels were built in the same directory, and which kernel would end up broken.

**Answer:** Because the source files of both kernels share identical names, the compiled object files also share identical names (e.g., main.o, trap.o). If both kernels were built in the same directory, the second build could overwrite or reuse object files from the first build with different compilation settings, causing the next link or incremental build to use incompatible objects. Depending on the build order, either the host or guest kernel could end up broken, although an already linked kernel binary would not necessarily be affected.


## Part 2: Reading and writing guest memory

### Question 2.1

> `gva2gpa()` tests bit 7 (`PS`) of the entry only at the PDPT and PD levels. What does bit 7 mean in a PML4 entry and in a page-table entry (SDM Tables 5-15 and 5-20)? Describe a concrete guest mapping that a walk testing `PS` at every level would translate wrongly, and what it would return.

**Answer:** In a PML4 entry (level 3), bit 7 is reserved, while in a page-table entry (level 0), bit 7 functions as the Page Attribute Table (PAT) flag. If PS were tested at every level, a 4 KB page with PAT set would be incorrectly treated as a large page, causing the walk to stop prematurely at level 0 and compute an invalid translation.

### Question 2.2

> `gva2gpa()` reads every page-table entry through `gpa2kva()`, that is, through the EPT. Why can it not use `P2V()` on the table address, as xv6's own `walkpglevel()` (in `vm.c`) does for its page tables? Which memory would `P2V(table)` read? How does the CPU solve the same problem when the guest itself accesses memory (SDM 31.3.1)?

**Answer:** P2V() maps host physical addresses, whereas guest page tables live in guest-physical memory, meaning P2V(table) would read unrelated host kernel memory rather than the guest's page tables. The CPU solves this in hardware by translating guest-physical page-table addresses through the EPT for every level lookup.

### Question 2.3

> xv6's IDE driver reads a sector with `insl(0x1f0, b->data, BSIZE/4)`, 512 bytes into `b->data`. Suppose `b->data` starts 256 bytes before the end of a guest page. Describe, iteration by iteration, what `vmmem()` does with this request. Why would one translation followed by one 512-byte `memmove()` be wrong, even though the guest kernel maps its data to consecutive guest-physical pages?

**Answer:** vmmem() translates the starting guest-virtual address, copies the first 256 bytes into the current guest page, and then performs a second translation for the subsequent page to copy the remaining 256 bytes. A single translation followed by a 512-byte memmove() would fail because adjacent guest pages are not necessarily contiguous in host physical memory.

### Question 2.4

> `vmrun()` saves `GUEST_CR3` into `vm->cr3` after every exit. Why can `vmmem()` not simply call `vmread(GUEST_CR3)` when it needs the value? And why is the saved value never out of date when `vmmem()` uses it?

**Answer:** vmmem() cannot simply call vmread(GUEST_CR3) because VMREAD requires the relevant VMCS to be current on the CPU, which is not guaranteed after vmrun() has returned and released or cleared the VMCS. The saved value is never out of date because vmrun() captures GUEST_CR3 upon every VM exit before returning, and the guest cannot change CR3 while it is not executing.


## Part 3: Booting xv6 in a VM

### Question 3.1

> Before Step 1, the exception bitmap was all ones. Suppose you had
> kept it that way for the xv6 guest. What would happen the first
> time a user program in the guest dereferences a null pointer, and
> what would the hypervisor have to do to make the guest behave
> exactly as on a real machine? Why does `INT $64` not raise the
> same issue?

**Answer:** If the exception bitmap were kept at all ones, any guest hardware exception (such as a page fault from a null pointer dereference) would cause a VM exit to the hypervisor instead of being handled directly by the guest's own IDT. To make the guest behave like a real machine, the hypervisor would have to inspect the exit and reinject the exception into the guest with the appropriate error code and fault information. INT $64 does not raise the same issue because a software interrupt executed via the INT instruction is normally delivered through the guest's IDT and is not intercepted merely because its vector is set in the exception bitmap.

### Question 3.2

> `CPUID` causes a VM exit unconditionally, while instructions such
> as `HLT` exit only if the VMCS asks for it (SDM 28.1.2 and 28.1.3).
> Why would a CPU designer make `CPUID` always exit? Use what you
> did in Step 3 as an example, and give one more reason a
> hypervisor might want to change what the guest sees.

**Answer:** CPU designers make CPUID always exit because virtualization requires the hypervisor to virtualize and constrain the hardware features visible to a guest. As done in Step 3, the hypervisor intercepts CPUID to hide VMX support so that guests without nested virtualization support do not attempt to use nested virtualization structures. Another reason a hypervisor might want to change what a guest sees is to hide specific instruction sets or cache topologies (such as AVX or specific CPU manufacturer strings) that might not be fully emulated or supported across heterogeneous host migrations.

### Question 3.3

> `loadkernel()` copies each segment to `p_paddr`. What would happen,
> exactly, if it used `p_vaddr` instead? And what would go wrong if
> `vmcreate()` did not zero guest memory, given that `loadkernel()`
> copies only `filesz` bytes of each segment?

**Answer:** If loadkernel() used p_vaddr (virtual address) instead of p_paddr (physical address) to copy segments, it would place kernel segments at the wrong guest-physical addresses, potentially outside allocated guest memory, because the kernel's high virtual addresses are not the physical load addresses expected during boot. If vmcreate() did not zero guest memory, leftover garbage data from previous allocations or hypervisor memory would reside in the uninitialized space between filesz and memsz, causing undefined behavior or corrupting the BSS section.

### Question 3.4

> Your MP table describes one processor with APIC id 0. (a) If its
> APIC id were 1, where exactly would the guest stop, and why would
> you see no message? (b) Suppose instead you listed two processors,
> with ids 0 and 1. Read `startothers()` in `main.c` and
> `lapicstartap()` in `lapic.c`: what would the guest do, and why
> can our zeroed APIC page never make it work?

**Answer:** (a) If the APIC ID were 1 instead of 0, the guest would stop inside mpinit() or mycpu() when looking up the bootstrap processor's APIC ID in cpus[], panicking with an "unknown apicid" error before printing any console message since uartinit() has not run yet. (b) If you listed two processors (IDs 0 and 1), the guest would enter startothers() and attempt to send an INIT-SIPI-SIPI inter-processor interrupt sequence via the local APIC to wake up CPU 1. Our zeroed APIC page can never make it work because it is a passive, un emulated memory region that cannot send or receive actual hardware APIC inter-processor interrupts or manage secondary core startup sequences.


## Part 4: Interrupts

### Question 4.1

> `nextpending()` delivers the highest pending vector first. Which
> rule of a local APIC does this imitate (SDM 13.8.3), and what does a
> real local APIC also take into account that we ignore? With the timer
> (32) and the disk (46) both pending, which goes first, and what happens
> to a second timer tick that arrives before the guest has taken the
> first?

**Answer:** nextpending() mimics the local APIC's interrupt priority selection by servicing the pending interrupt with the highest numerical vector first. A real local APIC also takes into account priority classes (the upper four bits of the vector), the task priority register (TPR), and in-service interrupts, which our software bitmap ignores. With both the timer (vector 32) and the disk (vector 46) pending, the disk goes first because 46 is greater than 32; if a second timer tick arrives before the guest takes the first, its bit in the pending set is already set, so the duplicate tick is simply dropped (overwritten).

### Question 4.2

> Rule 1 of `vmxinject()` re-injects an event whose delivery was
> interrupted by a VM exit. For each of (a) a timer interrupt we injected,
> (b) a page fault raised by a guest instruction, (c) an `int $64` system
> call: is the event lost if we do not re-inject it, and why? For (c),
> what goes wrong if we re-inject it but forget the instruction length?

**Answer:** For (a) a timer interrupt we injected, the event is lost if not re-injected because its bit in vm->pending was cleared upon injection and the guest has not completed receiving it. For (b) a page fault and (c) an int $64 system call, the events can also be lost if their delivery was interrupted by a VM exit, because the CPU has already begun event delivery and the guest may not simply re-execute the original instruction; therefore, the IDT-vectoring information must be used to re-inject them. For (c), forgetting the software interrupt's instruction length can cause an incorrect saved return RIP, potentially returning to the INT instruction instead of the following instruction and repeating the system call.

### Question 4.3

> Why must `vmrun()` return to user space once per host tick?
> Describe what the guest would do, and what you would see at the
> terminal, if it returned only on I/O and HLT exits while the guest sits
> at an idle shell prompt and you type a key. Why not return on every
> external-interrupt exit instead?

**Answer:** vmrun() must return to user space once per host tick so that runxv6 can poll for keyboard input and inject the guest's timer interrupts. If it returned only on I/O and HLT exits, an idle guest would spin in its scheduler without returning to runxv6, so typed keys would not be delivered and the guest would receive no timer interrupts. Returning on every external-interrupt exit would also work, but would cause unnecessary user-space transitions for unrelated host interrupts, whereas once per tick is sufficient.

### Question 4.4

> Why does `vmxinject()` not inject an external interrupt when
> the guest has `RFLAGS.IF = 0`? Give two reasons: one from the VM-entry
> checks, one from what xv6 is doing when IF is 0. Why is waiting for the
> next exit of any kind not good enough, so that we need interrupt-window
> exiting?

**Answer:** vmxinject() does not inject an external interrupt when RFLAGS.IF = 0 because VM-entry validation rules forbid injecting maskable external interrupts when interrupts are disabled, and xv6 uses IF = 0 during critical sections or interrupt handlers where interrupts must be blocked. Waiting for the next arbitrary VM exit is insufficient because, after xv6 enables interrupts again, it might continue executing without another VM exit for a long time. Interrupt-window exiting ensures a VM exit occurs when the guest becomes ready to accept a pending external interrupt.

### Question 4.5

> Our guest has one CPU. List what the hypervisor and `runxv6`
> would need in order to give it two. Think about the local APIC ID each
> CPU reads from the same guest-physical page, how xv6 starts the second
> CPU (`lapicstartap()`), where each interrupt should go, the VMCS, and
> the fact that an xv6 process has a single thread.

**Answer:** To support two CPUs, the hypervisor would need separate VMCS regions and guest register states for each vCPU, distinct local APIC IDs in the MP tables, and per-vCPU APIC state so each processor reads its own ID from the same guest-physical APIC address. lapicstartap() in xv6 would need to be emulated to handle startup IPIs (INIT-SIPI-SIPI) by starting the secondary vCPU with the appropriate initial state, while interrupts would need to be routed to the correct vCPU. Furthermore, because an xv6 process has a single thread of execution, the host monitor would need multiple host threads or a scheduling loop to execute both vCPUs, either concurrently or by time-slicing them.


## Part 5: Devices and string I/O

### Question 5.1

> With our design, reading one 512-byte sector costs one VM exit for
> the data instead of 128. Explain why the kernel can advance RIP past a
> `rep insl` that has not executed a single iteration. What would the kernel
> and `runxv6` have to do differently if `runxv6` moved only one dword per
> exit?

**Answer:** With our design, a rep insl instruction is fully emulated through a single idestring() operation, copying all 512 bytes at once so only one VM exit occurs. The kernel can advance RIP past it immediately because the hypervisor has simulated the complete memory transfer and register updates (RDI, RCX), even though the instruction itself has not executed any iterations in the guest. If runxv6 moved only one dword per exit, the kernel would need to preserve and update the repetition state and arrange for the remaining iterations to be handled through subsequent VM exits, turning a single block transfer into 128 separate VM exits and 128 separate transfers.

### Question 5.2

> Suppose a guest executed `std` before `rep insl` (DF = 1). What
> would the CPU do with RDI, and which bytes of memory would it fill? What
> would our `idestring()` do instead? Sketch the change that would handle
> it (which register tells you DF, and how would the address and the RDI
> update change?).

**Answer:** If DF = 1 (set by std), the CPU would decrement RDI by 4 after each dword transfer, filling memory at RDI, RDI-4, RDI-8, and so on, starting from the initial RDI address. Our idestring() assumes DF = 0 and always increments the memory address and RDI upwards. To handle this, the kernel would need to inspect the direction flag (DF, bit 10) in the saved RFLAGS register, copy each dword to a decreasing destination address, and subtract total_bytes from RDI instead of adding it.

### Question 5.3

> The guest's keys arrive as serial input, never as PS/2 keyboard
> interrupts. Why is the serial port the natural choice here? What would
> `runxv6` need in order to emulate the keyboard instead (which ports,
> which vector, and what would it have to do to each character)?

**Answer:** The serial port is the natural choice because text input and output in xv6 can be easily streamed character-by-character over a standard COM port that runxv6 can emulate directly in user space. To emulate a PS/2 keyboard instead, runxv6 would need to emulate ports 0x60 (data) and 0x64 (status/control), inject hardware interrupt vector 33 (IRQ1 mapped through T_IRQ0), and translate typed host keystrokes into make and break scan codes.

### Question 5.4

> Nobody displays the guest's VGA memory at 0xB8000, and yet the
> guest's output is complete. Why? And why, even so, do the CRT controller's
> two ports have to be emulated?

**Answer:** The guest's output is complete because the guest writes characters to the serial port in addition to VGA text memory, and runxv6 forwards the serial output to the host terminal. However, the CRT controller ports still have to be emulated because xv6's cgaputc() reads and updates the CRT controller's cursor position registers, and unhandled port accesses could produce incorrect cursor values or prevent console output from functioning correctly.

### Question 5.5

> `struct vmexit` has no field that names a device: there is nothing
> like "disk read" or "serial write". Where does the knowledge that port
> 0x1F0 is a disk live, and why is it better there than in the kernel? Name
> the matching pieces in KVM and QEMU.

**Answer:** The knowledge that port 0x1F0 is a disk lives entirely in the user-level monitor program (runxv6), which is better than being in the kernel because it keeps the kernel hypervisor modular and minimal. In standard virtualization stacks, the matching pieces are QEMU (acting as the user-space device model and monitor) and KVM (acting as the in-kernel hypervisor module handling core VMX transitions).
