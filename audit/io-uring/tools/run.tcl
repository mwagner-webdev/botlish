# run.tcl -- the acceptance run of the io_uring census (audit/io-uring;
# IO-URING-VIABILITY-CENSUS-MILESTONE-1.md): builds the scenario application
# in a private directory, compiles every scenario program with -warnings
# error, runs each natively and checks its claims on its trace.
#
#   tclsh9.0 audit/io-uring/tools/run.tcl [-keep DIR] [-only NAMES]
#                                         [-traces FILE]
#
# Exit status 0 when every claim holds, 1 otherwise, 2 when the host cannot
# run it (no io_uring: the probe's errno is printed). -keep DIR builds the
# application in DIR and leaves it there (bench.tcl -dir DIR reuses it).
# -traces FILE writes every run's trace there (its timings are one run's).
#
# The timing claims are bounds on a shared machine, generous enough for a
# loaded 4-core container; each failure carries the measurement.
set here [file dirname [file normalize [info script]]]
source [file join $here app.tcl]

set keep ""
set only {}
set traces ""
foreach {option value} $argv {
    switch -- $option {
        -keep { set keep [file normalize $value] }
        -only { set only $value }
        -traces { set traces [file normalize $value] }
        default {
            puts stderr "usage: tclsh9.0 audit/io-uring/tools/run.tcl \[-keep DIR\] \[-only NAMES\] \[-traces FILE\]"
            exit 2
        }
    }
}

set dir $keep
if {$dir eq ""} {
    set dir [file join [file tempdir] uring-app-[pid]]
}

set failures 0
set claims 0

proc claim {name ok detail} {
    incr ::claims
    if {$ok} {
        puts "ok    $name"
    } else {
        incr ::failures
        puts "FAIL  $name: $detail"
    }
}

proc wanted {name} {
    expr {[llength $::only] == 0 || $name in $::only}
}

# Program NAME's trace under ARGUMENTS and ENVIRONMENT (its executable is
# built once).
proc trace {name {arguments {}} {environment {}}} {
    if {![info exists ::built($name)]} {
        if {[catch {uringApp::executable $::dir $name} message]} {
            set ::built($name) [list "BUILD FAILED: [string range $message 0 1500]"]
        } else {
            set ::built($name) ""
        }
    }
    if {$::built($name) ne ""} {
        return $::built($name)
    }
    set t [uringApp::run [file join $::dir $name] $arguments $environment]
    lappend ::recorded "== $name [join $arguments { }][expr {[llength $environment] ? "  ($environment)" : ""}]" {*}$t ""
    return $t
}
set recorded {}

proc num {t label} {
    set n [uringApp::num $t $label]
    expr {$n eq "" ? "missing" : $n}
}

# Every "LABEL N" pair of EXPECTED holds in trace T.
proc holds {name t expected} {
    set wrong {}
    foreach {label want} $expected {
        set got [num $t $label]
        if {$got ne $want} {
            lappend wrong "$label: $got, expected $want"
        }
    }
    claim $name [expr {[llength $wrong] == 0}] "[join $wrong {; }] -- [join [lrange $t 0 3] { | }]"
}

uringApp::create $dir

# The host: is there a ring to test?
set probe [trace smoke]
if {[num $probe status] ne "0"} {
    puts "no io_uring on this host (status [num $probe status]): [join [lrange $probe 0 2] { | }]"
    if {$keep eq ""} {
        file delete -force $dir
    }
    exit 2
}

if {[wanted smoke]} {
    holds smoke-file-life $probe {
        "nop result" 0 opened 1 written 11 fsync 0 read 11 close 0 "read closed" -9
        inflight 0 "leaked at close" 0
    }
    claim smoke-text [expr {"text hello, ring" in $probe}] [join $probe { | }]
    claim smoke-one-syscall-an-operation [expr {[num $probe enters] == 7}] "enters [num $probe enters] for 7 operations"
}

if {[wanted echo]} {
    foreach {label arguments environment} {
        sequential {8 200 64 0} {}
        pipelined {8 200 64 1} {}
        large-messages {4 20 65536 0} {}
        large-pipelined {4 20 65536 1} {}
        gc-stress {4 50 512 1} {BOTLISH_NATIVE_GC_STRESS 1}
        coop-taskrun {8 100 64 1} {BOTLISH_URING_SETUP coop}
        plain-ring {8 100 64 1} {BOTLISH_URING_SETUP plain}
    } {
        lassign $arguments conns messages
        set t [trace echo $arguments $environment]
        holds echo-$label $t [list replies [expr {$conns * $messages}] "client errors" 0 connections $conns \
            overflow 0 dropped 0 inflight 0 "leaked at close" 0]
        set ::echo($label) $t
    }
    # What the ring is for: fewer syscalls than messages.
    set seq [expr {[num $::echo(sequential) syscalls] / 1600.0}]
    set pipe [expr {[num $::echo(pipelined) syscalls] / 1600.0}]
    claim echo-syscalls-per-echo [expr {$seq < 1.0 && $pipe < 0.6}] [format "sequential %.2f, pipelined %.2f syscalls an echo" $seq $pipe]
    claim echo-setup-modes [expr {[num $::echo(sequential) "setup flags"] != [num $::echo(plain-ring) "setup flags"]}] \
        "setup flags [num $::echo(sequential) {setup flags}] and [num $::echo(plain-ring) {setup flags}]"
    set t [trace echo-epoll {8 200 64}]
    holds echo-epoll-control $t {replies 1600 "client errors" 0 connections 8}
    set epoll [expr {[num $t syscalls] / 1600.0}]
    claim echo-fewer-syscalls-than-epoll [expr {$epoll > 3.0 && $seq < $epoll / 3}] [format "epoll %.2f, io_uring %.2f syscalls an echo" $epoll $seq]
}

if {[wanted cancel]} {
    set t [trace cancel]
    holds cancel-scope-end $t {
        "A token positive" 1 "A inflight at scope end" 1 detached 1 "A cancels queued" 1
        "A inflight a turn later" 0 "records for it" 0 "A later recv" 16 "A echoed" 16
        "A client verified" 1
    }
    holds cancel-revoked $t {
        "B inflight while waiting" 1 "B recv_wait after revoke" -125 "B inflight after revoke" 0
        "B client verified" 1
    }
    holds cancel-untaken-descriptor $t {
        "C accept completed" 1 "token matches" 1 "C descriptors while held" 2 "after scope end" 1
        "C stale records" 0 "descriptors after" 0
    }
    holds cancel-abandoned-task $t {
        "D inflight while waiting" 1 "D tasks abandoned" 1 "detached by it" 1 "leaked at close" 0
        "dropped completions" 0
    }
    set t [trace cancel {} {BOTLISH_NATIVE_GC_STRESS 1}]
    holds cancel-gc-stress $t {
        "A later recv" 16 "B inflight after revoke" 0 "descriptors after" 0 "D tasks abandoned" 1
        "leaked at close" 0
    }
}

if {[wanted wake]} {
    set t [trace wake]
    holds wake-posts $t {received 300 "out of order" 0 "refused posts" 0}
    set late [num $t "posts later than 5 ms"]
    set max [num $t "max latency us"]
    claim wake-prompt [expr {$late <= 3 && $max < 30000}] "late $late max $max us"
    holds wake-burst $t {"burst received" 2000}
    claim wake-burst-batched [expr {[num $t "burst syscalls"] < 1000}] "[num $t {burst syscalls}] syscalls for 2000 records"
    holds wake-idle $t {"idle turns" 1 "idle syscalls" 1}
    claim wake-idle-cpu [expr {[num $t "idle cpu us"] < 6000}] "cpu [num $t {idle cpu us}] us"
    claim wake-timers-never-early [expr {[lsearch -glob $t "timer early*"] < 0}] [join [lsearch -all -inline -glob $t "timer*"] { | }]
    set lateness [lmap line [lsearch -all -inline -glob $t "timer us*"] {lindex $line end}]
    claim wake-timers-prompt [expr {[llength $lateness] == 2 && [tcl::mathfunc::max {*}$lateness] < 20000}] "worst lateness $lateness us"
    holds wake-readiness $t {"watch readiness bits" 1 "is the listener" 1 "watch echoes verified" 3 "leaked at close" 0}
}

if {[wanted files]} {
    foreach {label arguments} {depth-1 {256 65536 1 256} depth-8 {256 65536 8 32} small-blocks {4096 4096 4 1024}} {
        lassign $arguments blocks chunk
        set t [trace files $arguments]
        holds files-$label $t [list bytes [expr {$blocks * $chunk}] "sum ok" 1 reads $blocks "leaked at close" 0]
        set ::files($label) $t
    }
    claim files-batched [expr {[num $::files(depth-8) syscalls] <= 40}] "[num $::files(depth-8) syscalls] syscalls for 256 reads at depth 8"
    set t [trace files-sync {256 65536}]
    holds files-sync-control $t {bytes 16777216 "sum ok" 1 reads 256}
}

if {[wanted sync]} {
    set t [trace sync 256]
    holds sync-completes $t {"fsync result" 0 megabytes 256 "leaked at close" 0}
    set took [num $t "fsync us"]
    set beats [num $t "heartbeats during fsync"]
    set gap [num $t "longest heartbeat gap us"]
    if {$took < 20000} {
        # Storage that syncs 256 MiB in under 20 ms shows nothing either way.
        puts "skip  sync-loop-stays-live (the fsync took only $took us)"
    } else {
        claim sync-loop-stays-live [expr {$beats >= $took / 2000 && $gap < 50000}] \
            "fsync $took us, $beats heartbeats during it, longest gap $gap us"
    }
    set ::syncLine "fsync of 256 MiB in flight for $took us: $beats heartbeats of 1 ms, longest gap $gap us"
}

if {[wanted nops]} {
    set t [trace nops {5000 1}]
    holds nops $t {nops 5000 "nop syscalls" 5000 yields 5000 "yield syscalls" 0 "leaked at close" 0}
}

# The adapter's own count of its syscalls against the kernel's (strace).
if {[wanted strace] && [auto_execok strace] ne ""} {
    set log [file join $dir strace.log]
    set result [file join $dir echo.result]
    file delete $result
    set ::env(BOTLISH_NATIVE_RESULT) $result
    set here [pwd]
    cd $dir
    set status [catch {exec strace -f -e trace=io_uring_enter -o $log [file join $dir echo] 8 100 64 1 2>@1} output]
    cd $here
    unset ::env(BOTLISH_NATIVE_RESULT)
    if {$status || ![file exists $log]} {
        puts "skip  strace-agrees (strace cannot trace here: [string range $output 0 200])"
    } else {
        set f [open $log r]
        set traced [regexp -all -line {io_uring_enter\(} [read $f]]
        close $f
        set f [open $result r]
        regexp {syscalls (\d+)} [read $f] -> counted
        close $f
        # The close's own cancel-and-wait rounds come after the count.
        claim strace-agrees [expr {$traced >= $counted && $traced <= $counted + 4}] "strace saw $traced io_uring_enter calls, the adapter counted $counted"
    }
}

if {$keep eq ""} {
    file delete -force $dir
}
if {$traces ne ""} {
    set f [open $traces w]
    puts $f [join $recorded \n]
    close $f
}
if {[info exists ::syncLine]} {
    puts $::syncLine
}
puts "[expr {$claims - $failures}] of $claims claims hold"
exit [expr {$failures > 0}]
