# Program a PDI on the VP1902 with the Vivado Hardware Manager (batch).
#
#   vivado -mode batch -source vivado_program_pdi.tcl -tclargs <pdi> [hw_server_url]
#
# Used instead of XSDB `device program`, which refuses to program while the
# Versal boot ROM is in an error state; the Hardware Manager resets the
# device first, as in the team's GUI flow. (Same as examples/NET_RTP/tools.)

set pdi [file normalize [lindex $argv 0]]
set url [expr {[llength $argv] > 1 ? [lindex $argv 1] : "localhost:3121"}]
regsub {^TCP:} $url {} url
open_hw_manager
connect_hw_server -url $url -allow_non_jtag
open_hw_target
set device [lindex [get_hw_devices -filter {PART =~ "xcvp1902*"}] 0]
if {$device eq ""} {error "No xcvp1902 device on $url"}
current_hw_device $device
refresh_hw_device -update_hw_probes false $device
set_property PROGRAM.FILE $pdi $device
set_property PROBES.FILE {} $device
set t0 [clock milliseconds]
program_hw_devices $device
puts [format "PROGRAMMED %s in %.1f s" $pdi [expr {([clock milliseconds] - $t0) / 1000.0}]]
close_hw_target
disconnect_hw_server
close_hw_manager
