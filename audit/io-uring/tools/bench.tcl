# bench.tcl -- the measurements of the io_uring census (audit/io-uring;
# IO-URING-VIABILITY-CENSUS-MILESTONE-1.md): the same echo server on the
# production epoll driver and on the io_uring prototype (two ways), the same
# file read with the blocking read and with read operations, and the cost
# of one operation.
#
#   tclsh9.0 audit/io-uring/tools/bench.tcl [-dir DIR] [-runs N] [-quick 1]
#                                           [-parts "echo file cold nop"]
#
# -dir DIR: an application run.tcl -keep DIR built (else a private one is
# built and removed). Each configuration runs N times (default 5); the
# median is reported. Prints tab-separated rows:
#
#   echo   VARIANT CONNS SIZE MESSAGES  wall-us  loop-cpu-us  syscalls
#                                       loop-kernel-us
#   file   VARIANT CHUNK BLOCKS DEPTH   wall-us  loop-cpu-us  syscalls
#   cold   VARIANT CHUNK BLOCKS DEPTH   wall-us  loop-cpu-us  syscalls
#          (the file evicted from the page cache before it is read)
#   nop    ROUNDS BATCH                 cpu-us   syscalls     yield-cpu-us
#
# "loop cpu" is the CPU time of the loop's own thread (the clients run on
# other threads of the same process), "loop kernel" the part of it spent in
# the kernel (getrusage: the scheduler tick's resolution, so trust it over a
# whole run, not a short one). Run it on an otherwise idle machine.
set here [file dirname [file normalize [info script]]]
source [file join $here app.tcl]

set dir ""
set runs 5
set quick 0
set parts {echo file cold nop}
foreach {option value} $argv {
    switch -- $option {
        -dir { set dir [file normalize $value] }
        -runs { set runs $value }
        -quick { set quick $value }
        -parts { set parts $value }
        default {
            puts stderr "usage: tclsh9.0 audit/io-uring/tools/bench.tcl \[-dir DIR\] \[-runs N\] \[-quick 1\] \[-parts PARTS\]"
            exit 2
        }
    }
}
set private [expr {$dir eq ""}]
if {$private} {
    set dir [file join [file tempdir] uring-bench-[pid]]
    uringApp::create $dir
}
foreach name {echo echo-epoll files files-sync nops} {
    if {![file exists [file join $dir $name]]} {
        uringApp::executable $dir $name
    }
}

proc median {values} {
    set sorted [lsort -integer $values]
    lindex $sorted [expr {[llength $sorted] / 2}]
}

# The medians of LABELS over RUNS runs of program NAME with ARGUMENTS; a run
# whose CHECK label is not WANT fails the benchmark.
proc measure {name arguments labels check want} {
    foreach label $labels {
        set seen($label) {}
    }
    for {set i 0} {$i < $::runs} {incr i} {
        set t [uringApp::run [file join $::dir $name] $arguments]
        if {[uringApp::num $t $check] ne $want} {
            puts stderr "$name $arguments: $check is [uringApp::num $t $check], expected $want: [join [lrange $t 0 4] { | }]"
            exit 1
        }
        foreach label $labels {
            lappend seen($label) [uringApp::num $t $label]
        }
    }
    lmap label $labels {median $seen($label)}
}

puts "# [exec uname -sr], [exec nproc] processors, $runs runs each (medians)"
set total [expr {$quick ? 4000 : 32000}]
foreach conns [expr {"echo" in $parts ? {1 8 64} : {}}] {
    foreach size {64 4096 16384} {
        set messages [expr {$total / $conns}]
        foreach {variant name extra} {epoll echo-epoll {} uring echo 0 uring-pipelined echo 1} {
            set row [measure $name [list $conns $messages $size {*}$extra] {"wall us" "loop cpu us" syscalls "loop kernel us"} replies [expr {$conns * $messages}]]
            puts [join [list echo $variant $conns $size [expr {$conns * $messages}] {*}$row] \t]
            flush stdout
        }
    }
}
foreach chunk [expr {"file" in $parts ? {4096 65536} : {}}] {
    set blocks [expr {($quick ? 8 : 64) * 1048576 / $chunk}]
    set row [measure files-sync [list $blocks $chunk] {"wall us" "loop cpu us" syscalls} "sum ok" 1]
    puts [join [list file read $chunk $blocks 1 {*}$row] \t]
    foreach depth {1 8} {
        set row [measure files [list $blocks $chunk $depth [expr {$blocks / $depth}]] {"wall us" "loop cpu us" syscalls} "sum ok" 1]
        puts [join [list file uring $chunk $blocks $depth {*}$row] \t]
        flush stdout
    }
}
foreach chunk [expr {"cold" in $parts ? {65536} : {}}] {
    set blocks [expr {($quick ? 8 : 64) * 1048576 / $chunk}]
    set row [measure files-sync [list $blocks $chunk 1] {"wall us" "loop cpu us" syscalls} "sum ok" 1]
    puts [join [list cold read $chunk $blocks 1 {*}$row] \t]
    foreach depth {1 8 32} {
        set row [measure files [list $blocks $chunk $depth [expr {$blocks / $depth}] 1] {"wall us" "loop cpu us" syscalls} "sum ok" 1]
        puts [join [list cold uring $chunk $blocks $depth {*}$row] \t]
        flush stdout
    }
}
foreach {rounds batch} [expr {"nop" in $parts ? {20000 1 2000 16} : {}}] {
    set row [measure nops [list $rounds $batch] {"cpu us" "nop syscalls" "yield cpu us"} nops [expr {$rounds * $batch}]]
    puts [join [list nop $rounds $batch {*}$row] \t]
}
if {$private} {
    file delete -force $dir
}
