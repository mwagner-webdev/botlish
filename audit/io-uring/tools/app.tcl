# app.tcl -- the scenario application of the io_uring census (audit/io-uring;
# IO-URING-VIABILITY-CENSUS-MILESTONE-1.md): a private directory holding the
# scenario programs (programs/*.bot), the fixtures' archive (fixture/*.c,
# built into native/), the prototype driver installed by hand under
# .bot_modules/uring (package/uring, its adapter built there) and the
# production epoll driver installed as an application installs it
# (tools/event-loop-linux.tcl). Sourced; uringApp::create DIR builds it,
# uringApp::executable DIR NAME builds program NAME's executable.
namespace eval uringApp {
    variable here [file dirname [file normalize [info script]]]
    variable audit [file dirname $here]
    variable root [file dirname [file dirname $audit]]
}
source [file join $uringApp::root tools event-loop-linux.tcl]

proc uringApp::cc {} {
    expr {[info exists ::env(CC)] && $::env(CC) ne "" ? $::env(CC) : "cc"}
}

proc uringApp::archive {lib sources args} {
    set objects {}
    foreach source $sources {
        set object [file join [file dirname $lib] [file rootname [file tail $source]].o]
        exec [cc] -O2 -Wall -Wextra -Werror -fPIC -pthread {*}$args -c $source -o $object
        lappend objects $object
    }
    file delete $lib
    exec ar rcs $lib {*}$objects
    file delete {*}$objects
    return $lib
}

# Build the application in DIR (created; its previous content removed).
proc uringApp::create {dir} {
    variable audit
    file delete -force $dir
    file mkdir [file join $dir native]
    foreach path [glob -directory [file join $audit programs] *.bot] {
        file copy $path $dir
    }
    eventLoopLinux::install $dir
    set package [file join $dir .bot_modules uring]
    file mkdir [file join $package native]
    file copy [file join $audit package uring uring.bot] $package
    archive [file join $package native liburing_proto.a] [list [file join $audit package uring native uring.c]]
    archive [file join $dir native libfxn.a] [list [file join $audit fixture fxn.c] [file join $audit fixture fxp.c]]
    return $dir
}

# Program NAME of the application in DIR as a standalone executable
# (compiled with -warnings error); the executable's path.
proc uringApp::executable {dir name} {
    variable root
    set here [pwd]
    cd $dir
    try {
        exec [info nameofexecutable] [file join $root main.tcl] -warnings error -emit-native-executable $name.bot 2>@1
    } finally {
        cd $here
    }
    return [file join $dir $name]
}

# Run EXECUTABLE with ARGUMENTS in its directory (ENVIRONMENT: variable
# pairs): the trace its program returned, a list of lines without their
# "t=N: " prefixes.
proc uringApp::run {executable arguments {environment {}}} {
    set result [file join [file dirname $executable] [file tail $executable].result]
    file delete $result
    set saved {}
    foreach {name value} [list BOTLISH_NATIVE_RESULT $result {*}$environment] {
        lappend saved $name [expr {[info exists ::env($name)] ? [list 1 $::env($name)] : [list 0 {}]}]
        set ::env($name) $value
    }
    set here [pwd]
    cd [file dirname $executable]
    try {
        set status [catch {exec $executable {*}$arguments 2>@1} output]
    } finally {
        cd $here
        foreach {name was} $saved {
            if {[lindex $was 0]} {
                set ::env($name) [lindex $was 1]
            } else {
                unset ::env($name)
            }
        }
    }
    if {$status || ![file exists $result]} {
        return [list "FAILED: [string range $output 0 2000]"]
    }
    set f [open $result r]
    set text [read $f]
    close $f
    set lines {}
    foreach line [split $text \n] {
        if {[lindex $line 0] eq "value"} {
            foreach item [lindex $line 1 1] {
                lappend lines [regsub {^t=\d+: } [lindex $item 1] {}]
            }
        } elseif {$line ne ""} {
            lappend lines "RESULT: $line"
        }
    }
    return $lines
}

# The number after LABEL in TRACE's first line holding it, "" when none does.
proc uringApp::num {trace label} {
    foreach line $trace {
        if {[regexp -- "(?:^| )$label (-?\\d+)" $line -> n]} {
            return $n
        }
    }
    return ""
}
