# HW3 answers

Fill in this file and hand it in with your code (your HW1 and HW2
answers stay in answers.md and answers-hw2.md). Replace each
`(your answer)` with two or three sentences. Keep the question numbers
(part.question), and do not delete the questions.

- **Name:** Nafiur Rahman Khadem
- **Machine and environment you tested on** (QEMU with or without KVM, or Bochs): CADE lab machine lab1-19 with QEMU without KVM
- **How far did you get?** (for example "the guest boots to a shell", or "stuck in part 4"):


## Part 1: A guest in ring 3

### Question 1.1

> In 64-bit mode the guest kernel cannot run in ring 1 (see "Why not ring 1?"). Suppose it did anyway, with the same shadow page tables. Name one piece of host memory it could then read or write that it cannot from ring 3, and the SDM rule that allows it.

**Answer:** If a 64-bit guest kernel ran in ring 1 with shadow page tables, it could read or write host memory mapped in those shadow page tables, such as host's process table or kernel stack where the page-table entry's `U/S` (User/Supervisor) bit is `0`. Under the Intel SDM's paging privilege rules, CPL 0, 1, and 2 are all treated as supervisor privilege levels and can access supervisor (`U/S = 0`) pages, whereas CPL 3 is restricted to user (`U/S = 1`) pages.

### Question 1.2

> The guest kernel is linked at 4 TB. What would go wrong if it kept the host's `KERNBASE`, 8 TB, and the hypervisor mapped it there in the shadows? Think of the first trap from the guest.

**Answer:** If the guest kernel kept the host's KERNBASE at 8 TB, its mappings would conflict with the host kernel's mappings in the shadow page tables. On the first trap from the guest, the CPU would switch to the host's kernel stack and jump to the host's trap handler without a change of page table, but those addresses would refer to guest memory or be incorrectly mapped, causing the host's trap handling to fail.

### Question 1.3

> `pv_enter()` points `TSS.RSP0` just below its own frame. Suppose it left `RSP0` at the top of the kernel stack. Describe what the guest's first exit would overwrite and what would happen when `pv_exit` returns.

**Answer:** If `pv_enter()` left `TSS.RSP0` at the top of the kernel stack instead of just below its own frame, the first trap or exit from the guest into the hypervisor would push the hardware trap/interrupt frame onto the top of the stack, overwriting data already stored there (such as saved state or return frames). When `pv_exit` later restores the stack pointer and executes `ret`, it would pop corrupted or clobbered values including a bogus return address or frame pointer, leading to a crash or hijacked control flow.

### Question 1.4

> A host timer tick arrives while the guest runs. List, in order, the functions it passes through in the host kernel until the guest runs again, and say why `pvhandle()` calls `yield()` for it.

**Answer:** When a host timer tick arrives while the guest runs, it passes through the interrupt vector, alltraps(), trap(), pvexit(), pv_exit(), pvloop(), and pvhandle(), which calls yield(). When the host scheduler schedules runpv again, yield() returns, and pvloop() calls pvintr() and pv_enter() to resume the guest. `pvhandle()` calls `yield()` on a host timer tick so the host scheduler can preempt the guest vCPU and run other host processes or threads fairly.

### Question 1.5

> The hypercall gate has DPL 3, so the guest's user programs can reach it as well as the guest's kernel. Why can't the hypervisor simply give the gate DPL 1 or 2 and let only the guest kernel through? (Which CPL does the guest kernel run at?)

**Answer:** Giving the hypercall gate DPL 1 or 2 would block the guest kernel because both the guest kernel and its user programs run at CPL 3. Because privilege checks compare the caller's CPL against the gate's DPL, a DPL of 1 or 2 would cause a general-protection fault when the guest kernel invokes it.

## Part 2: Shadow page tables

### Question 2.1

> `pvfill()` gives every shadow entry `PTE_U`, including the guest kernel's pages. What keeps the guest's user programs from reading the guest kernel's memory? What would they be able to do if `pvfill()` skipped the mode check in step 3 of the contract? Give an example with xv6's `struct proc`.

**Answer:** Guest user programs cannot read the guest kernel's memory because the guest kernel's pages are not mapped into `pv.shadow[1]` (the user-mode shadow page table), even though entries in `pv.shadow[0]` carry `PTE_U`. If `pvfill()` skipped the mode check in step 3, a guest user program could fault on a guest-kernel address and have `pvfill()` copy that translation into `pv.shadow[1]` with `PTE_U` set. In xv6, it could read or overwrite another process's struct proc, modifying its page-table pointer or saved execution state.

### Question 2.2

> In the stats line at the beginning of this handout, the guest made 144 `CR3` loads and took 10907 shadow fills, about 75 per load. Most of these refill the guest kernel's own mappings, which are the same in every one of the guest's page tables. Propose a way to keep them across a `CR3` load. What must the guest promise for it to be correct, and which feature of the real CPU does the same (SDM 5.10.2.4)?

**Answer:** The hypervisor can keep guest kernel mappings across a CR3 load by invalidating only guest user mappings while leaving the guest kernel mappings intact. For this to be correct, the guest must promise that these kernel mappings are identical across its address spaces and are not changed without explicitly invalidating the corresponding shadow entries. On real hardware, global pages (PTE_G with CR4.PGE enabled) provide the same optimization by retaining global TLB entries across CR3 loads.

### Question 2.3

> Suppose `pvwalk()` did not check the table addresses in the guest's entries. Describe what a malicious guest kernel could write in its page tables to make the host read memory outside the guest, and what the host would do with what it read.

**Answer:** Without bounds-checking table addresses in `pvwalk()`, a malicious guest kernel could write a guest-physical address at or above `PV_MEM` into `pv.cr3` or any page-table entry so that `pv.mem[table / PGSIZE]` indexes beyond `pv.mem[]`. The host would interpret the resulting out-of-bounds value as a pointer to a page table and read host memory through it, treating the contents as page-table entries, permissions, and guest-physical frame numbers, potentially mapping unintended host memory frames into the guest's shadow page tables.

### Question 2.4

> A guest user program reads the byte at 0x40000100000, the guest kernel's first page. Follow the access step by step, from the CPU's fault to the guest kernel's message that kills the program: which shadow is loaded, why it has no entry, what `pvwalk()` and `pvfill()` return, and what `pvhandle()` does next. (Part 4 delivers the fault; you can answer from `pvhandle()`'s code.)

**Answer:** When the user program reads `0x40000100000` which lies in the guest kernel's virtual address range with `pv.user` set, `pv.shadow[1]` is active and has no mapping for that address because `pv.shadow[1]` only holds user-mode mappings. `pvwalk()` walks the guest's page tables for `0x40000100000`, finds a valid kernel mapping whose permissions lack `PTE_U`, and `pvfill()` rejects it and returns `-1` because `pv.user` is set and `perm` does not grant `PTE_U`. Seeing `pvfill()` return `-1`, `pvhandle()` treats the fault as a real guest page fault and delivers it to the guest kernel (via Part 4's fault delivery), which kills the offending user program.

## Part 3: Paravirtualizing the guest kernel

### Question 3.1

> xv6 reads `IF` with `readrflags()` in `mycpu()`, `pushcli()`, `popcli()` and `sched()`. For each, say what would go wrong in the guest with the native version, as if the others had been fixed. Why does the same code work in the host kernel?

**Answer:**
* **`mycpu()`:** Native `readrflags()` sees hardware `IF = 1` (since the guest runs in ring 3 where host interrupts remain enabled), so it panics immediately with "mycpu called with interrupts enabled".
* **`pushcli()`:** Native `readrflags()` records `intena = 1` from hardware `IF` instead of the prior virtual interrupt state (`pvcpu.vif`), so even if interrupts were already disabled (`pvcpu.vif == 0`) before `pushcli()`, `popcli()` will later think interrupts were previously enabled.
* **`popcli()`:** Native `readrflags()` sees hardware `IF = 1` even when virtual interrupts are disabled, causing panic with "popcli - interruptible".
* **`sched()`:** Native `readrflags()` sees hardware `IF = 1` instead of checking virtual interrupts off, causing panic with "sched interruptible".
* **Why the host kernel works:** The host kernel runs in ring 0 with real hardware `IF` controlled directly by `CLI`/`STI`, so hardware `RFLAGS.IF` accurately reflects whether interrupts are enabled on that CPU.

### Question 3.2

> `cli()` makes no hypercall. How and when does the hypervisor learn that the guest's interrupts are off? Suppose it delivered the timer interrupt anyway while the guest holds `ptable.lock` in `scheduler()`. What would the guest's timer handler do, and how would the guest fail?

**Answer:** The hypervisor learns that virtual interrupts are disabled by reading `pvcpu.vif` in the shared `struct pvcpu` through pvintr() before each guest entry. If the hypervisor delivered a timer interrupt while the guest held `ptable.lock` in `scheduler()`, the guest's timer handler would run in the middle of the critical section and call `yield()`, which attempts to acquire ptable.lock before calling `sched()`. Since the lock is already held by the interrupted `scheduler()` context on the same CPU, xv6 would panic with a deadlock on "acquire".

### Question 3.3

> Suppose `sti()` did not check `pvcpu.pending`. Which interrupts would wait, and for how long at most? Think of a disk request in Part 5: the device finishes it and raises IRQ 14 while the guest is inside `iderw()`, holding `disk.lock`. Which programs in the guest would get slower, and by how much per request?

**Answer:** Any device interrupt that arrives while `pvcpu.vif == 0` such as IRQ 14 from the virtio disk in Part 5 would wait in `pv.pending` until the next exit into the hypervisor, which in the worst case is the next host timer tick (up to 10 ms). When the disk finishes a request while the guest is inside `iderw()` holding `disk.lock`, the thread sleeping on that disk operation waits for the IRQ 14 completion wakeup. Any guest program waiting on disk I/O (or blocked on `disk.lock` / dependent filesystem locks) would be slowed down by up to ~10 ms per disk request (the remaining time until the next host timer tick).

### Question 3.4

> `MOV` from `CR2` is privileged, so `rcr2()` must change anyway. But suppose it were not: would the guest's page-fault handler read the right address from the real `CR2`? Think of what happens between the guest's fault and the moment its handler reads `CR2`, right after a `CR3` load emptied the shadows.

**Answer:** No, even if reading CR2 were allowed in ring 3, the guest's page-fault handler would not reliably read the correct faulting address. After the hypervisor delivers a guest page fault, executing the guest's handler may cause additional shadow page faults on its instructions, stack, or data, particularly after a CR3 load emptied the shadows. These faults overwrite the real CR2 before the handler reads it, whereas `pvcpu.cr2` preserves the address of the original fault delivered to the guest.

## Part 4: Traps and interrupts

### Question 4.1

> `pviret()` keeps only the `FL_GUEST` bits of the guest's `rflags` and forces `FL_IF` on. Name two bits outside `FL_GUEST` that a guest could set if `pviret()` copied `rflags` unmasked, and what each would let it do to the host. Why must `IF` be forced on, rather than copied?

**Answer:** If `pviret()` copied `rflags` unmasked, a guest could raise IOPL to 3, allowing it to perform port I/O and execute CLI/STI directly, or set TF to generate single-step debug exceptions and frequent traps into the host. `FL_IF` must be forced on in the real `RFLAGS` because the guest executes in ring 3 under the hypervisor while interrupt masking is tracked virtually via `pvcpu.vif`; keeping real `IF = 1` ensures the host kernel always receives hardware interrupts and retains control of the CPU.

### Question 4.2

> A program in the guest executes `int $0x82` with `rax` = 5 and `rdi` = the guest-physical address of a page table it built in its own memory. What does the hypervisor do, and what does the guest kernel print? Why is the error code 1042, and what would happen if `pvhcall()` served the hypercall instead?

**Answer:** Because `rax = 5` (`HC_LCR3`) came from guest user mode, the hypervisor rejects the hypercall and delivers a general-protection fault (vector 13). The guest kernel prints a trap message for vector 13 and kills the offending user process. The error code is 1042 = (0x82 << 3) | 2, where bits 15–3 encode the IDT entry index (130), bit 1 indicates that the error refers to the IDT, and bit 0 is cleared because the fault originates from a software instruction rather than an external event. If `pvhcall()` served the hypercall instead, a guest user program could swap the active page table root (`pv.cr3`) to a page table it constructed itself, bypassing kernel memory protection.

### Question 4.3

> `pvtrap()` builds the frame on `pv.kstack` for a trap from the guest's user mode, but on the current stack for a trap from its kernel mode. Describe what would go wrong if it always used `pv.kstack`, with a timer interrupt that arrives while the guest kernel runs a system call.

**Answer:** If `pvtrap()` always used `pv.kstack` even when trapping from guest kernel mode, a timer interrupt arriving while the guest kernel was executing a system call would push its interrupt frame onto `pv.kstack` instead of the current kernel stack (`pv.tf.rsp`). That would overwrite data on `pv.kstack` (such as an earlier trap/syscall frame) and corrupt the stack layout so `pviret()` or the interrupted system call pops bogus return addresses, registers, or stack pointers, crashing the guest kernel.

### Question 4.4

> The hypervisor delivers interrupts only when it enters the guest. You type a key while the guest runs a program that loops in user mode without system calls. Which exit lets the guest see the key, and what is the longest it can take? Why is there no such delay for the disk interrupt that `runpv` raises in Part 5?

**Answer:** While a guest user program loops without system calls, the next host timer tick causes an exit, allowing `pvintr()` to deliver the pending console interrupt before the guest resumes, so the delay is at most one host timer period (10 ms). In contrast, `runpv` raises the disk interrupt through `pvinject()` while the guest is already stopped, but the interrupt remains pending because `iderw()` holds `disk.lock` and virtual interrupts are disabled. When the guest sleeps and the scheduler enables interrupts, `sti()` detects `pvcpu.pending` and makes an `HC_STI` hypercall, allowing the disk interrupt to be delivered without waiting for another host timer tick.

## Part 5: A virtio disk

### Question 5.1

> Count the exits for one 512-byte block in HW2 (xv6's IDE driver, `idestart()` and `ideintr()`, against `runxv6`) and in HW3. Then use the stats line above: what fraction of all exits went to `runpv`, and what was most of the rest?

**Answer:** In HW2, reading one 512-byte block requires 10 I/O exits (eight in `idestart()` and two in `ideintr()`), while writing requires nine (all in `idestart()`), since the emulated disk is never busy and each `idewait()` performs exactly one status-port read. In HW3, both reading and writing a block require three device-related exits to `runpv`: writing `QueueNotify`, reading `InterruptStatus`, and writing `InterruptACK`. From the statistics, only 160/17341 = 0.923% of all exits went to `runpv`, while most of the rest were shadow page-table fills (10907/17341 = 62.9% of all exits), followed by hypercalls handled within the host kernel.

### Question 5.2

> `dorequest()` copies each descriptor out of guest memory once. Suppose a device ran on another CPU while the guest kept running, and it read `d[1].len` from guest memory once for the range check and once more for the copy. Describe how a malicious guest kernel would use that to make the device write outside the disk image. Why is our `runpv` safe from it even if it read twice?

**Answer:** If a device ran concurrently with the guest and read `d[1].len` twice, a malicious guest kernel could race to set `d[1].len` to `512` (passing the range check) and then immediately overwrite `d[1].len` to a huge value before the device copied the data, causing the device to write past the end of the disk image. Our `runpv` is safe from this TOCTOU race even if it read `d[1].len` twice because `runpv` only executes while the guest vCPU is stopped (not running concurrently on another CPU), so guest memory cannot change between reads.

### Question 5.3

> A bug in `dorequest()` (say, no range check) lets the guest write anywhere in `runpv`'s memory. What is the worst the guest can do to the host then, and which check in the kernel stops it there? Compare with a device model that runs inside the host kernel, as KVM's `vhost` drivers do: what would the same bug allow, and why do hypervisors accept that risk?

**Answer:** If a bug in `dorequest()` let the guest write anywhere in `runpv`'s address space, the worst the guest could do is hijack the user-mode `runpv` process and perform operations available to that process, but host page-table protection and the `argptr()` check in `sys_pvmem()` prevent it from directly overwriting host kernel memory. In contrast, a kernel-space device model like KVM's `vhost` runs inside the host kernel, so the same bug could allow a malicious guest to overwrite arbitrary host kernel memory and potentially gain ring-0 privileges. Hypervisors accept that risk for the performance benefit of avoiding user-space transitions and unnecessary data copies.

### Question 5.4

> `iderw()` writes the available ring entry, then increments `avail.idx`, with barriers. Our device runs only while the guest is stopped. Would the driver still work without the barriers, or with the two stores swapped? Describe a device for which it would not, and what it would do wrong.

**Answer:** Because our `runpv` device runs only while the guest is stopped, the driver would still work without barriers or even with the two stores swapped, since no concurrent device thread reads `avail.idx` in between. On a real or concurrent virtio device (such as QEMU/KVM or a hardware device polling or receiving notifications asynchronously), omitting barriers or incrementing `avail.idx` before writing the ring entry lets the compiler reorder stores or lets the device read a stale/uninitialized `avail.ring` slot for the new `avail.idx`, processing garbage or a stale descriptor index.

### Question 5.5

> When `viowrite(VIRTIO_MMIO_QUEUE_NOTIFY, 0)` returns, our device has already finished the request. Could `iderw()` read the used ring right then, and skip the interrupt and its two exits? What would the driver then assume about the device, and which real devices would break it?

**Answer:** Yes, because our synchronous `runpv` device has already completed the request when `viowrite(VIRTIO_MMIO_QUEUE_NOTIFY, 0)` returns, `iderw()` could read the used ring immediately and process the completion without waiting for an interrupt. However, the driver would then assume that virtio block requests always complete before `QueueNotify` returns. This assumption would break on asynchronous virtio-blk devices, such as QEMU/KVM's virtio-blk with asynchronous I/O, because they may complete the request after the guest resumes execution.
