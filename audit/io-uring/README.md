# io_uring viability census

The evidence of `docs/IO-URING-VIABILITY-CENSUS-MILESTONE-1.md`: a prototype
io_uring driver of `std::event_loop`, its scenario programs, the harnesses
that check and measure them, and a probe of a ring driven from Botlish alone.

An experiment. Nothing here is loaded by the compiler, the standard library,
a released package or the test suite, and nothing here is production code:
the report says what a production driver would keep and what it would change.

| Path | What it is |
|---|---|
| `package/uring/uring.bot` | The prototype driver: the contexts `Uring` (a `std::event_loop::Driver`) and `Ops` (completion operations, watches, endpoints), and `Op`, the resource an operation in flight is. |
| `package/uring/native/uring.c` | Its C adapter: one ring per loop, raw syscalls (no liburing), the operations' buffers. |
| `fixture/fxn.c`, `fixture/fxp.c` | Test peers: client threads on blocking sockets, producer threads, clocks, a file. |
| `programs/*.bot` | The scenarios: `smoke`, `echo` (io_uring) and `echo-epoll` (the production driver, the control), `cancel`, `wake`, `sync`, `files` and `files-sync` (the blocking read, the control), `nops`; `fxn`, `params`, `tally` and `ulog` are their shared modules. |
| `pure/pure.bot` | The ring driven from Botlish alone: libc's `mmap` and `syscall`, layouts, native views and edits. No C of ours. |
| `repro/*.bot` | Two programs the compiler rejects, on purpose: the language rules that decide where a ring and its buffers can live. |
| `tools/app.tcl` | Builds the scenario application in a private directory (both drivers installed, the fixtures' archive). |
| `tools/run.tcl` | The acceptance run: every scenario compiled with `-warnings error`, run natively, its claims checked. |
| `tools/bench.tcl` | The measurements. |
| `tools/pure.tcl` | Compiles and runs `pure/pure.bot` and checks its claims. |
| `results/` | One run of each, on the machine `host.txt` names: `acceptance.txt` and `traces.txt` (run.tcl), `bench.tsv` and `bench-cold.tsv` (bench.tcl, and its `-parts cold`), `pure.txt`, `repro.txt`. |

## Running it

Linux with io_uring available to the process (5.11 or later; the prototype
uses `DEFER_TASKRUN` where the kernel has it, 6.1), a C compiler, `ar`, and
the native backend built (`cargo build --release --manifest-path
native/Cargo.toml`). Where io_uring is refused (a seccomp filter, a
container's policy, `kernel.io_uring_disabled`), `run.tcl` says so and exits
with status 2.

```bash
tclsh9.0 audit/io-uring/tools/run.tcl
```

```bash
tclsh9.0 audit/io-uring/tools/bench.tcl
```

```bash
tclsh9.0 audit/io-uring/tools/pure.tcl
```

`run.tcl -keep DIR` leaves the application in `DIR`; `bench.tcl -dir DIR`
reuses it. The benchmark wants an otherwise idle machine.
