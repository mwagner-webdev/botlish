# pure.tcl -- the ring driven from Botlish alone (audit/io-uring/pure;
# IO-URING-VIABILITY-CENSUS-MILESTONE-1.md, "The ring in Botlish"): compiles
# pure.bot (-warnings error) in a private directory, runs it natively -- also
# under GC stress -- and checks its claims.
#
#   tclsh9.0 audit/io-uring/tools/pure.tcl [-nops N]
#
# Exit status 0 when every claim holds, 1 otherwise, 2 when the host has no
# io_uring or lays its rings out another way (the program says which).
set here [file dirname [file normalize [info script]]]
source [file join $here app.tcl]

set nops 20000
foreach {option value} $argv {
    switch -- $option {
        -nops { set nops $value }
        default {
            puts stderr "usage: tclsh9.0 audit/io-uring/tools/pure.tcl \[-nops N\]"
            exit 2
        }
    }
}
set dir [file join [file tempdir] uring-pure-[pid]]
file mkdir $dir
file copy [file join [file dirname $here] pure pure.bot] $dir
set status 0
try {
    uringApp::executable $dir pure
    set t [uringApp::run [file join $dir pure] [list $nops]]
    if {[string match "RingFailed*" [lindex $t 0]]} {
        puts "this host's ring cannot be driven by the probe: [lindex $t 0]"
        set status 2
    } else {
        set failures 0
        foreach {name ok} [list \
            file-life [expr {[uringApp::num $t opened] == 1 && [uringApp::num $t written] == 39 && [uringApp::num $t read] == 39 && [uringApp::num $t closed] == 0}] \
            text [expr {"text written by Botlish through its own ring" in $t}] \
            one-syscall-an-operation [expr {[uringApp::num $t syscalls] == $nops + 4}] \
            no-file-left [expr {![file exists [file join $dir uring-pure.tmp]]}]] {
            puts "[expr {$ok ? "ok   " : "FAIL "}] pure-$name"
            incr failures [expr {!$ok}]
        }
        set stress [uringApp::run [file join $dir pure] 2000 {BOTLISH_NATIVE_GC_STRESS 1}]
        set ok [expr {"text written by Botlish through its own ring" in $stress && [uringApp::num $stress syscalls] == 2004}]
        puts "[expr {$ok ? "ok   " : "FAIL "}] pure-gc-stress"
        incr failures [expr {!$ok}]
        if {$failures} {
            puts [join $t " | "]
        }
        puts [format "%d no-op operations, %d us of CPU: %.2f us an operation (queue, io_uring_enter, read the completion)" \
            $nops [uringApp::num $t "cpu us"] [expr {[uringApp::num $t "cpu us"] / double($nops)}]]
        set status [expr {$failures > 0}]
    }
} on error {message} {
    puts "FAILED: [string range $message 0 2000]"
    set status 1
} finally {
    file delete -force $dir
}
exit $status
