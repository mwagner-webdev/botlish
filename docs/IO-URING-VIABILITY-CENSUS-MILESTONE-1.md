# IO-URING-VIABILITY-CENSUS-MILESTONE-1.md

Is io_uring a viable way to do I/O in Botlish? A capability census and two
executable prototypes: an io_uring driver of `std::event_loop` with
completion-based operations, and a ring driven from Botlish alone.

A census, not an implementation milestone. No compiler, runtime,
standard-library or package behavior changed. The experiment's code is
`../audit/io-uring/` (its README lists it): a prototype driver module and
its C adapter, seven scenario programs, two controls (the production epoll
driver, the blocking read), the ring driven from Botlish, three harnesses
and one run's results.

Evidence labels, used throughout:

* **Observed** -- demonstrated by a program run here (Linux 6.18.44, glibc
  2.39, x86-64, 4 processors, the native backend; the output is in
  `../audit/io-uring/results/`).
* **Static** -- established by reading code or existing documents.
* **Inferred** -- follows from documented kernel or vendor behavior, not
  exercised here.
* **Projected** -- a proposal, not demonstrated.

## Contents

1. Answer and recommendation
2. What exists today
3. The two rules that decide the design
4. The prototype
5. Abandoned operations
6. Acceptance
7. Measurements
8. The ring in Botlish
9. Findings
10. What a production version would need
11. What this census did not do

## 1. Answer and recommendation

**Yes, io_uring is viable in Botlish today, with no change to the language,
the compiler or the runtime** (observed). A driver written as the existing
Linux driver is -- a Botlish module over a C adapter -- implements
`std::event_loop::Driver` on one ring and adds completion operations: recv,
send, read, write, accept, openat, close, fsync. A TCP echo server, a file's
whole life, cross-thread wakeups, timers and readiness watches run on it, 37
claims checked, also under GC stress and on all three ring setup modes.

The fit is closer than expected: the scheduler's native record is four
scalars (slot, generation, a, b) and a completion queue entry is three
(user data, result, flags). A completion *is* a record. Nothing in
`std::event_loop` had to change.

**It is not faster here** (observed). On a loopback echo the ring cuts
syscalls per message from 3-4 to 2 (one connection), 0.25 (eight) and 0.03
(sixty-four), and the loop's CPU per message and the throughput stay within
the benchmark's noise of the epoll driver's. Reading a file is slower
through the ring than with the blocking `read`: 14-70% from the page cache,
13-48% from this machine's storage. Three quarters of the loop's CPU in the
echo is the kernel's TCP work, which neither driver changes.

**What it buys is reach, not speed.** Readiness cannot express a slow
operation on a regular file: a file is always "ready", and `fsync(2)`,
`openat(2)` and a read that misses the page cache block their caller. Every
file operation in the standard library today blocks the loop's thread for
as long as the storage takes (static). Through the ring, a 256 MiB `fsync`
was in flight for 266 ms while a 1 ms heartbeat task ran 250 times, its
longest gap 1.8 ms (observed).

**Recommendation** (projected). Do not replace the epoll driver, and do not
add io_uring as a second driver package. Instead:

1. Make *completion operations* the Linux driver's I/O interface, as the
   prototype's `Ops` is: an operation is started, delivers one record, and
   is an owned resource until its result is taken.
2. Implement them in the driver's adapter on two backends: io_uring where
   the process may use it, and readiness plus the ordinary syscall where it
   may not. io_uring is refused to many processes (section 9, F6), so it
   can never be the only backend.
3. Keep the operations' buffers in the adapter, with one copy each way
   (section 3). A zero-copy path needs a new language capability and
   nothing measured here asks for one.
4. Take file operations first. They are where the ring does something the
   current driver cannot; sockets gain nothing measurable.

The rest of this report is the evidence for those four points and the nine
findings a production milestone would start from.

## 2. What exists today

Static, from the tree at 357f1cf.

| Layer | What it does | How it reaches the kernel |
|---|---|---|
| `std::io` (`IO` context trait) | print, write to the standard streams | blocking; completes short writes |
| `std::linux` | `write`, `read`, `openat`, `close`, `getdents64`, ... | one raw syscall each, blocking, no libc |
| `std::linux::fs`, `std::io::fs` | whole-file and directory operations | the above, blocking |
| `std::event_loop` | tasks (coroutines), timers, sources, the turn | none: a driver supplies time, waiting and records |
| `packages/event_loop_linux` | the production driver: `Linux` (Driver) and `Native` (watches, endpoints, pumps) | a C adapter: epoll, an eventfd, one-shot readiness watches |
| `packages/http`, `packages/process_linux` | an HTTP client; child processes | require `event_loop_linux::Native` by name |

Two facts follow. Asynchronous I/O in Botlish is *readiness*: a watch says a
descriptor can be read, and the program then makes its own blocking-free
syscall. And there is no asynchronous file I/O at all: `std::linux::fs`
blocks, and a watch of a regular file would report it ready at once.

## 3. The two rules that decide the design

io_uring needs two things of its user that Botlish's memory model treats as
exceptional. Both are refused by the compiler today, and each refusal is
reproduced in `../audit/io-uring/repro/` (observed, `results/repro.txt`).

**The kernel keeps a buffer's address until the operation completes.**
Botlish byte storage reaches C only for the duration of one call
(C-POINTER-BORROWING.md): the parameter's contract must say `noescape`.
`repro/retained-buffer.bot` passes `Bytes` to a C function that may keep the
pointer and is rejected:

> byte storage (std::abi::bytes::Bytes) is exposed to C only for a call that
> cannot keep the pointer ... a pointer C keeps after the call needs storage
> that outlives the call, which nothing provides yet (FOREIGN-BORROW)

The collector does not move objects (static: `native/src/runtime/heap.rs`),
so the missing piece is not a stable address but a guarantee of liveness
across the gap, and a `MutableBytes` is a value: the kernel writing into
one some turns later is not something the value model describes.

**The rings are memory the kernel and the program share.** `mmap(2)` through
the raw syscall transport returns its address as an Int, and nothing makes a
pointer of an Int (C-ABI-TYPES.md). `repro/address-from-int.bot` is rejected
(BINARY-OPERAND): a native view needs a `std::ffi::c::Ptr`, "which only
foreign code hands out".

So a buffer the kernel holds must be native memory, and the ring must be
mapped by foreign code. That leaves three places to put them:

| Where the ring and buffers live | Status |
|---|---|
| A C adapter owns both; Botlish copies bytes in and out through `noescape` exposures | the prototype (sections 4-7) |
| Botlish owns both as native memory from libc, through layouts | works, measured (section 8) |
| Botlish byte storage handed to the kernel in place (zero copy) | refused by the language; needs retained or pinned storage (F9) |

## 4. The prototype

`../audit/io-uring/package/uring/`: `uring.bot` (461 lines) over
`native/uring.c` (1,159 lines, 31 C functions of scalars and borrowed byte
pointers, raw syscalls, no liburing). Its shape follows the production
adapter so the two can be compared function by function.

**The driver contract.** `Uring` implements the eight operations of
`std::event_loop::Driver`. `block(deadline)` is at most one syscall:
`io_uring_enter` submits everything queued since the last wait and sleeps
until a completion, a wakeup or the deadline (`IORING_ENTER_EXT_ARG`'s
timespec, microseconds). With nothing to submit, nothing that could have
completed and no sleep wanted, it makes none.

**Wakeups.** One eventfd, read by an operation of the ring itself. A post
from another thread completes that read, which ends the sleep; the read is
queued again by the next wait, at no syscall of its own. The endpoints
(per-source record rings, `-EAGAIN` when full) are the production adapter's,
unchanged in protocol.

**Operations.** Each is a submission queue entry written in memory -- no
syscall -- and one record when its completion arrives: `Event.a` the result
(bytes, a descriptor, 0, or the kernel's `-errno`), `Event.b` the
operation's token. A data operation's buffer is the adapter's, one `malloc`
per operation:

* `send`, `write` and `openat`'s path copy the `Bytes` in when the operation
  is queued (a `read noescape` exposure). The `Bytes` is free at once.
* `take` copies a `recv`'s or `read`'s bytes out when its result is taken (a
  `write noescape` exposure into a fresh `MutableBytes`).

The kernel never holds an address of Botlish storage, and Botlish never
holds an address at all.

**Readiness, kept.** A watch is a one-shot `POLL_ADD` operation delivering
the production driver's record (readiness bits, descriptor). Arming it costs
no syscall; the epoll driver's costs one `epoll_ctl`.

**Setup.** `DEFER_TASKRUN | SINGLE_ISSUER` where the kernel has them:
completions are posted only while the loop's own thread is inside
`io_uring_enter`, which matches "a Vm stays on the thread that made it".
The adapter falls back to `COOP_TASKRUN`, then to the plain ring, and reads
the shared memory with acquire loads and release stores throughout, so all
three are correct.

**Using it.** The echo server's connection task, whole:

```botlish
nomethod fn sequential(fd: int, size: uring::Capacity, reg: std::event_loop::Reg, context ev: std::event_loop::Loop, u: uring::Ops, t: tally::Tally) -> int errors std::event_loop::SchedulerFault, std::event_loop::DriverFault:
    loop:
        got = uring::recv_wait(fd, size, reg)
        if got.result <= 0:
            break
        sent = uring::send_wait(fd, got.data, reg)
        if sent < 0:
            break
        tally::add(c_echoes, 1)
        tally::add(c_bytes, sent)
    0
```

The control (`programs/echo-epoll.bot`) needs a watch, a read, a
partial-write loop, an `EAGAIN` case and a re-arm for the same job.

## 5. Abandoned operations

The hazard of completion I/O is the operation nobody waits for any more:
the kernel still owns its buffer. The prototype answers it with two
mechanisms Botlish already has.

**The buffer is the adapter's**, so abandoning an operation can never free
memory the kernel may write. A *detached* operation is cancelled
(`IORING_OP_ASYNC_CANCEL`); its buffer is released by the adapter only when
its completion arrives, and no record is delivered.

**An operation in flight is an `Op`, a resource**
(LEXICAL-RESOURCE-CLEANUP-EXPLORATION-MILESTONE-1.md). Its cleanup detaches
it where its owner's lexical scope ends. No code path can leave an
operation in flight that refers to a program that has moved on.

`programs/cancel.bot` abandons an operation four ways (observed):

| How it is abandoned | What happens |
|---|---|
| A. Its owner's scope ends while it is in flight (a timeout) | detached, one cancel queued, nothing in flight a turn later, no record; bytes the peer sends afterwards arrive whole at the next recv |
| B. Its registration is revoked while its task waits | the wait returns, the Op's scope ends, detached |
| C. It completes and the result is never taken (an accept) | the accepted descriptor is closed by the detach: 2 descriptors while held, 1 after, 0 once the client gave up |
| D. Its task is abandoned by the loop | the coroutine is unwound, the Op's cleanup runs, detached; 0 buffers leaked at close |

Case C needed a rule the first draft lacked: a result that *is* a kernel
resource (a descriptor from accept or openat) stays the adapter's until it
is taken, because the scheduler drops a record of a revoked registration as
stale without telling the driver.

Closing the ring needed one too: `close(2)` of a ring is not a
synchronization point. The kernel cancels a ring's requests from a work
queue after `close` returns and may write a buffer until then (inferred from
the kernel's teardown path). The adapter cancels everything, waits for the
completions (bounded), and would leak rather than free a buffer still in
flight. Every run of the census reports 0 leaked.

## 6. Acceptance

`tclsh9.0 audit/io-uring/tools/run.tcl` builds the scenario application in a
private directory, compiles every program with `-warnings error`, runs each
natively and checks its claims. One run: `results/acceptance.txt`; every
scenario's trace: `results/traces.txt`. All observed.

| Scenario | What is checked |
|---|---|
| `smoke` | nop, openat, write, fsync, read, close through the ring: 7 operations, 7 syscalls; a read of the closed descriptor is `-9` |
| `echo` | 1,600 echoes over 8 connections verified byte for byte by the clients, sequential and pipelined; 64 KiB messages (partial receives); under `BOTLISH_NATIVE_GC_STRESS=1`; on the `COOP_TASKRUN` and plain rings; 0 completions overflowed or dropped, 0 in flight and 0 leaked at close |
| `echo-epoll` | the control: the same clients against the production driver |
| `cancel` | the four abandonments of section 5, and again under GC stress |
| `wake` | 300 posts from a thread all arrive, in order, none later than 5 ms; 2,000 posts in a burst with Reliable backpressure (holds and releases); an idle 300 ms sleep is 1 turn and 1 syscall; no timer fires early; readiness watches |
| `sync` | the loop stays live during a 256 MiB fsync |
| `files` | 16 MiB read back with every byte summed, at depth 1 and 8 and with 4 KiB blocks |
| `nops` | 5,000 no-op operations, one syscall each; 5,000 bare turns, none |
| strace | the adapter's own count of its syscalls equals the kernel's |

A host where io_uring is refused is reported, never crashed on: with
`io_uring_setup` failing (`EPERM` and `ENOSYS`, injected with strace), the
driver's `status()` is the negated errno (-1, -38), and an operation started
anyway fails with `std::event_loop::DriverFault` (observed). `run.tcl` then
exits with status 2.

## 7. Measurements

`tclsh9.0 audit/io-uring/tools/bench.tcl`, five runs each, medians;
`results/bench.tsv`. "Loop CPU" is the CPU time of the loop's own thread;
the clients are threads of the same process on the same four processors.
The matrix was run twice and single cells moved by up to 19 points between
the runs, so differences under about 15% are noise.

### 7.1 Echo: the same server, the same clients

32,000 ping-pong messages in all. `epoll` is the production driver with
`std::linux::read` and `write`; `uring` waits for each send before the next
recv; `uring-pipelined` queues an echo's send and the next recv together.

| Connections | Message bytes | Driver | Syscalls / message | Loop CPU µs / message | In the kernel | Messages / s |
|---:|---:|---|---:|---:|---:|---:|
| 1 | 64 | epoll | 4.00 | 20.4 | 74% | 26,039 |
| 1 | 64 | uring | 2.00 | 21.2 (+4%) | 70% | 26,714 |
| 1 | 64 | uring-pipelined | 2.00 | 20.4 (+0%) | 69% | 26,807 |
| 1 | 4096 | epoll | 4.00 | 21.9 | 75% | 23,505 |
| 1 | 4096 | uring | 2.00 | 23.6 (+8%) | 72% | 23,156 |
| 1 | 4096 | uring-pipelined | 2.00 | 23.6 (+7%) | 71% | 22,403 |
| 1 | 16384 | epoll | 4.00 | 26.1 | 71% | 17,408 |
| 1 | 16384 | uring | 2.00 | 27.4 (+5%) | 68% | 17,665 |
| 1 | 16384 | uring-pipelined | 2.00 | 29.9 (+15%) | 70% | 16,456 |
| 8 | 64 | epoll | 3.15 | 16.3 | 75% | 59,090 |
| 8 | 64 | uring | 0.25 | 15.8 (-3%) | 80% | 62,630 |
| 8 | 64 | uring-pipelined | 0.25 | 16.9 (+4%) | 80% | 58,173 |
| 8 | 4096 | epoll | 3.15 | 20.0 | 78% | 49,649 |
| 8 | 4096 | uring | 0.25 | 18.5 (-8%) | 74% | 53,191 |
| 8 | 4096 | uring-pipelined | 0.25 | 18.7 (-7%) | 74% | 52,485 |
| 8 | 16384 | epoll | 3.16 | 21.8 | 76% | 43,198 |
| 8 | 16384 | uring | 0.26 | 25.1 (+15%) | 70% | 38,553 |
| 8 | 16384 | uring-pipelined | 0.27 | 23.8 (+9%) | 73% | 40,580 |
| 64 | 64 | epoll | 3.02 | 17.1 | 79% | 54,030 |
| 64 | 64 | uring | 0.03 | 16.1 (-6%) | 83% | 57,257 |
| 64 | 64 | uring-pipelined | 0.03 | 15.7 (-8%) | 84% | 59,919 |
| 64 | 4096 | epoll | 3.02 | 19.6 | 77% | 47,849 |
| 64 | 4096 | uring | 0.03 | 19.2 (-2%) | 74% | 48,318 |
| 64 | 4096 | uring-pipelined | 0.03 | 19.5 (-1%) | 75% | 47,689 |
| 64 | 16384 | epoll | 3.02 | 25.3 | 68% | 36,659 |
| 64 | 16384 | uring | 0.03 | 26.1 (+3%) | 66% | 35,751 |
| 64 | 16384 | uring-pipelined | 0.03 | 22.8 (-10%) | 68% | 38,242 |

Reading it:

* **Syscalls fall by 2x to 100x.** The ring batches across connections: with
  64 connections one `io_uring_enter` carries about 30 messages' worth of
  operations. The epoll driver pays the wait once per turn but a read, a
  write and a re-arm per message, whatever the load.
* **CPU and throughput do not follow.** No cell is outside the noise in
  either direction consistently. 66-84% of the loop's CPU is spent in the
  kernel on both drivers: on loopback the sending syscall does the whole
  delivery to the peer. The syscall *boundary* the ring saves is a small
  part of that.
* **Pipelining does not reach one syscall a message at one connection.** The
  send completes at once, which ends the wait before the recv can complete.
  Suppressing a successful send's completion (`IOSQE_CQE_SKIP_SUCCESS`)
  would do it (inferred; not tried).

### 7.2 A file read from the page cache

64 MiB, every byte summed. `read` is `std::linux::read` in a loop, no event
loop; `uring` is read operations at explicit offsets, one task per unit of
depth.

| Block bytes | How | Syscalls / block | CPU µs / block | MiB / s |
|---:|---|---:|---:|---:|
| 4096 | read | 1.000 | 3.06 | 1,216 |
| 4096 | uring, depth 1 | 1.000 | 5.17 | 754 |
| 4096 | uring, depth 8 | 0.125 | 4.83 | 809 |
| 65536 | read | 1.001 | 37.05 | 1,681 |
| 65536 | uring, depth 1 | 1.000 | 42.26 | 1,445 |
| 65536 | uring, depth 8 | 0.125 | 45.27 | 1,378 |

The ring is 14-70% slower. A cached read completes while it is submitted,
so there is nothing to wait for and nothing to batch: what remains is one
more copy (kernel to adapter, adapter to Botlish), a scheduler turn and an
allocation per block. Depth 8 makes an eighth of the syscalls and gains
nothing.

The same 64 MiB in 64 KiB blocks with the file evicted from the page cache
first (`posix_fadvise`, so every read goes to the storage;
`results/bench-cold.tsv`):

| How | Syscalls / block | Wall ms | CPU ms |
|---|---:|---:|---:|
| read | 1.001 | 50.8 | 49.5 |
| uring, depth 1 | 1.000 | 57.4 | 55.5 |
| uring, depth 8 | 0.264 | 75.1 | 63.5 |
| uring, depth 32 | 0.087 | 72.9 | 56.6 |

Still slower, and more so with depth. This machine's virtual disk delivers
the cold file at 1.3 GiB/s to a sequential reader, whose readahead the
kernel recognizes; eight tasks reading interleaved offsets are not a
sequential reader. Overlapping reads would pay on storage where one read
takes long enough to be worth overlapping (inferred; no such device here).

So throughput is not the argument for the ring anywhere this census
measured. Liveness is: `sync` (section 1) is the same kind of blocking call
taking a quarter of a second.

### 7.3 One operation

| What | CPU |
|---|---:|
| A scheduler turn with no I/O (`yield_now`) | 0.46 µs |
| A no-op operation through the event loop: queue, wait, record, wake | 1.49 µs |
| The same, 16 queued per syscall | 1.27 µs each |
| A no-op operation on the ring driven from Botlish (section 8) | 0.36-0.42 µs |

Batching sixteen operations into one syscall saves 15% of an operation, not
94%: each completion still wakes its task in a turn of its own, and a record
crosses five C calls (block, take, generation, a, b) on its way to the
scheduler (F4).

## 8. The ring in Botlish

`../audit/io-uring/pure/pure.bot` (332 lines) drives a ring with no C of
ours (observed, `results/pure.txt`):

* `io_uring_setup` and `io_uring_enter` through libc's `syscall(2)`, a
  variadic `extern c fn`.
* Both rings mapped with libc's `mmap`, which returns a
  `std::ffi::c::Ptr`.
* The shared memory described by `layout`s -- `io_uring_params`, the ring
  header, the completion and submission entries as fixed arrays -- and read
  and written through native views and edits. The submission entry's
  buffer address is a pointer field.
* An operation's buffer is `calloc` memory, filled and emptied with `bcopy`
  declared once per direction (`read noescape`, `write noescape`).

It opens, writes, reads back and closes a file, every step an operation of
the ring, then runs 20,000 no-op operations at one syscall each: 0.36-0.42 µs
an operation, under a third of the adapter's path through the event loop.
It runs unchanged under GC stress.

The compiler raised no obstacle that was not also a correct objection. It
refused a pointer observed while a later argument ran code
(AFFINE-CONTEXT-COPY-OUT), refused pointer temporaries with no owner
(AFFINE-TEMPORARY-UNSUPPORTED), and reported the `direct module` marker as
unnecessary, because every raw call sat in a function requiring the
program's own `Ring` context.

Three limits, each a real constraint on a driver written this way:

1. **Offsets are data; a layout's are constants.** The kernel reports where
   each ring field is. The probe writes the layout of an 8-entry ring out
   and checks it against the kernel's answer before mapping anything,
   refusing a kernel that differs. A ring's size is fixed at compile time.
2. **No atomic access.** A native store is an ordinary store. That is
   sufficient only for a `DEFER_TASKRUN | SINGLE_ISSUER` ring (Linux 6.1),
   where the kernel touches the queues only inside the thread's own
   `io_uring_enter`. A ring whose completions arrive from kernel threads
   needs acquire and release accesses that a native edit does not promise.
3. **It needs libc.** The standard library's Linux layer is libc-free by
   design (raw syscall transports). It cannot map a ring: section 3's
   second rule.

So the pure route is real, and fast, but it does not put io_uring in `std`:
it trades the C adapter for a libc dependency and a kernel floor of 6.1.

## 9. Findings

**F1. A second driver package cannot serve the existing libraries.**
`packages/http` and `packages/process_linux` require
`event_loop_linux::Native`, a concrete context struct, by name (static). A
program that installs another driver gets MISSING-CONTEXT for them, by
design. An io_uring backend therefore belongs *inside* the Linux driver --
`evl_open(flags)` already takes a flags argument nothing reads -- or
`Native` has to become a context trait.

**F2. An operation cannot be inspected, only consumed.** The first draft had
`fn token(op: Op) -> int`. Calling it detached the operation: an `Op` is
affine, passing it moves it, and its scope then ended inside `token`. The
symptom was a recv that completed "early" with nothing in flight. What a
holder needs to know about an operation must come back beside it
(`uring::tagged` returns the Op and its token). The same will be true of any
resource-typed handle; a note in the resource documentation would have
saved the debugging.

**F3. A result that is a kernel resource needs an owner until it is taken.**
Section 5, case C. The scheduler drops stale records silently, which is
right for readiness and for scalars and leaks a descriptor for accept and
openat. The driver contract has no "this record was dropped" callback; the
prototype works around it by keeping the result in the operation.

**F4. One record per wake, five C calls per record.** `std::event_loop`
wakes a waiting task once per record and reads a record through
`take_record`, `record_gen`, `record_a`, `record_b`. Both were sized for
readiness, where a record is rare relative to the syscalls around it. With
completions every operation is a record, and section 7.3 shows the batch
saving mostly lost to it.

**F5. Completions must be delivered Reliable.** A readiness source is
`Coalesce`: two readiness records are one. Two completions are two results.
A registration that receives completions has to be `Reliable` with capacity
for its operations in flight, and the driver has to be able to hold any
record, including one with no buffer (the prototype defers an operation's
release until the scheduler asks for the next record, so that it can).

**F6. io_uring is often not available to a process** (inferred; this
container allows it, `kernel.io_uring_disabled` 0, observed). Container
runtimes' default seccomp profiles, Android's application sandbox and the
`kernel.io_uring_disabled` sysctl (Linux 6.6) all refuse it, and a refusal
is a policy, not a kernel too old to matter. A program cannot know before it
runs. This is the reason for recommendation 2: the operations need a
readiness backend with the same interface, chosen by the driver when it
opens, invisible to the program. That is one driver with two mechanisms,
not a runtime choice between drivers, which EVENT-LOOP-MILESTONE-1.md rules
out.

**F7. The kernel floor.** Inferred from the kernel's history; only 6.18 was
run. The prototype needs 5.11 for the wait's timeout argument and uses 5.19
features for cancel-all and whole-buffer sends; the mode measured needs 6.1.
The forced fallbacks (`BOTLISH_URING_SETUP=coop`, `plain`) pass on 6.18,
which shows the adapter's code for them is right, not that an old kernel
behaves the same.

**F8. No integer division or remainder operator.** `files.bot` takes its
block counts from the harness because of it. `mod`, `shift_right` and
`bit_and` exist and `pure.bot` uses them for ring indices; the help topic
`capability.integer-division` names them. Known, and noted only because
ring arithmetic is exactly this.

**F9. Zero copy is a language question, and unmotivated so far.** Handing
the kernel Botlish storage in place needs storage that is guaranteed alive
and unobserved until an operation completes: a pinned or retained byte
buffer with an affine owner, and a contract stronger than `noescape`. The
collector's non-moving heap makes the address stable already. But both
drivers copy today -- the epoll path zeroes a buffer, has the kernel fill a
private copy and freezes a prefix -- and the 16 KiB rows of section 7.1 show
no penalty for the ring's extra copy. Registered buffers, provided buffer
rings and zero-copy send all fit the adapter-owned design without it.

## 10. What a production version would need

Projected. In dependency order:

1. **The interface.** Decide `Op`, the operation set, the result types and
   the Reliable-delivery rule as the Linux driver's interface, independent
   of mechanism. Decide F1 (inside `event_loop_linux`, a new ABI version).
2. **A readiness backend for the same interface**, so the interface exists
   everywhere the driver does, and file operations on it through a small
   thread pool or, at first, blocking (which is today's behavior).
3. **The io_uring backend**, selected at open, with the prototype's close
   protocol and descriptor ownership.
4. **Scheduler batching** (F4): hand the scheduler several records per call,
   wake a task once for the records it has.
5. **The repository's usual proof**: a test file with real sockets, files
   and threads; a fuzzer of operation interleavings against a model; a
   mutant catalog (the prototype's obvious mutants: free a detached buffer
   at detach, drop the descriptor close, skip the wakeup's re-queue, free
   at ring close without waiting); GC-stress runs; an arm64 run.
6. **`std::linux::fs` on top**, for programs that run a loop. This is the
   user-visible result: file operations that do not freeze the loop.

Windows' I/O completion ports are completion-shaped as well, and macOS has
only readiness, so recommendation 1 and step 2 are also what a portable
asynchronous I/O interface would need (inferred).

## 11. What this census did not do

* **No real network and no slow storage.** Loopback TCP, a page cache and a
  virtual disk that reads 1.3 GiB/s cold are the cases where the ring has
  least to offer. The one slow operation measured is an fsync.
* **No advanced ring features**: SQPOLL, registered files and buffers,
  provided buffer rings, multishot accept and recv, zero-copy send, linked
  operations, `CQE_SKIP_SUCCESS`. Each is a plausible gain the adapter-owned
  design can take; none is measured.
* **One kernel, one architecture.** Linux 6.18 on x86-64. The adapter is
  portable C and the pure probe's syscall numbers are the generic ones, but
  nothing was run on arm64.
* **No profile.** "Three quarters of the CPU is in the kernel" is
  `getrusage`'s split of the loop's thread, not a profile of where in the
  kernel.
* **No mutants and no fuzzer.** The scenarios are positive tests with a few
  negative controls (the four abandonments, the injected setup failures).
  This is an experiment's standard of proof, not a milestone's.
* **Connect and UDP** are absent from the operation set; the clients are C
  threads.
