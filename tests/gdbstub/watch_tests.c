/* Exercise GDB/GUI watchpoint overlap through the real core memory path. */
#include <stdio.h>
#include <stdlib.h>

#include "../../core/debug/gdbstub.c"
#include "../../core/schedule.h"

static unsigned gui_stops;
static int stopped_reason;
static uint32_t stopped_value;
static const uint32_t watched_address = 0xd11000;

void gui_console_clear(void) {}
void gui_console_printf(const char *format, ...) { (void)format; }
void gui_console_err_printf(const char *format, ...) { (void)format; }
void gui_debug_close(void) {}
void gui_debug_open(int reason, uint32_t data) {
    stopped_reason = reason;
    (void)data;
    gui_stops++;
    stopped_value = mem_peek_long(watched_address);
}
asic_rev_t gui_handle_reset(const boot_ver_t *boot, asic_rev_t loaded,
                           asic_rev_t fallback, emu_device_t device, bool *python) {
    (void)boot; (void)fallback; (void)device; (void)python;
    return loaded;
}

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #condition); abort(); \
} } while (0)

int main(void) {
    /* No ROM or network is needed to test watch scheduling and memory accesses. */
    mem_init();
    cpu_init();
    sched_init();
    sched_reset();
    debug_init();
    cpu.L = cpu.ADL = true;
    cpu.registers.PC = 0xd10000;
    for (unsigned i = 0; i < 3; ++i) {
        debug_watch(watched_address + i, DBG_MASK_RW, true);
    }
    CHECK(change_breakpoint(4, watched_address, 3, true));
    mem_write_cpu(watched_address, 0x56);
    mem_write_cpu(watched_address + 1, 0x34);
    mem_write_cpu(watched_address + 2, 0x12);
    CHECK(gui_stops == 0 && debug.gdbWatch);
    debug_inst_start();
    CHECK(gui_stops == 1 && !debug.gdbWatch);
    CHECK(stopped_value == 0x123456);
    CHECK(mem_read_cpu(watched_address, false) == 0x56);
    CHECK(mem_read_cpu(watched_address + 1, false) == 0x34);
    CHECK(mem_read_cpu(watched_address + 2, false) == 0x12);
    CHECK(gui_stops == 1 && debug.gdbWatch);
    debug_inst_start();
    CHECK(gui_stops == 2 && !debug.gdbWatch);

    /* A wider GUI range can trigger before the first GDB-owned byte. The
       dummy connected handle is used only for memory accesses, never I/O. */
    CHECK(change_breakpoint(4, watched_address, 3, false));
    CHECK(change_breakpoint(4, watched_address + 1, 2, true));
    socket_fd = (gdb_socket_t)0;
    mem_write_cpu(watched_address, 0x9a);
    CHECK(debug.gdbWatch && !pending_watch_gdb);
    mem_write_cpu(watched_address + 1, 0x78);
    mem_write_cpu(watched_address + 2, 0x56);
    CHECK(gui_stops == 2 && pending_watch_gdb);
    CHECK(pending_watch_address == watched_address + 1);
    socket_fd = GDB_INVALID_SOCKET;
    debug_inst_start();
    CHECK(gui_stops == 3 && stopped_value == 0x56789a);
    socket_fd = (gdb_socket_t)0;
    CHECK(mem_read_cpu(watched_address, false) == 0x9a);
    CHECK(mem_read_cpu(watched_address + 1, false) == 0x78);
    CHECK(mem_read_cpu(watched_address + 2, false) == 0x56);
    CHECK(gui_stops == 3 && pending_watch_gdb);
    CHECK(pending_watch_address == watched_address + 1);
    socket_fd = GDB_INVALID_SOCKET;
    debug_inst_start();
    CHECK(gui_stops == 4 && !debug.gdbWatch);

    /* Removing GDB ownership leaves the GUI watches working immediately. */
    CHECK(change_breakpoint(4, watched_address + 1, 2, false));
    mem_write_cpu(watched_address, 0xab);
    CHECK(gui_stops == 5 && stopped_value == 0x56789a);
    CHECK(mem_read_cpu(watched_address, false) == 0xab);
    CHECK(gui_stops == 6 && stopped_value == 0x5678ab);
    CHECK(!debug.gdbWatch);

    /* With no socket, gui_debug_open records stops that would reach GDB. */
    debug_flag(DBG_IGNORE, true);
    uint32_t pc = cpu.registers.PC;
    debug_watch(pc, DBG_MASK_EXEC, true);
    debug_inst_fetch();
    CHECK(gui_stops == 6);
    CHECK(change_breakpoint(0, pc, 1, true));
    debug_inst_fetch();
    CHECK(gui_stops == 7 && stopped_reason == DBG_BREAKPOINT);
    CHECK(change_breakpoint(0, pc, 1, false));
    debug_step(DBG_STEP_IN, 0);
    debug_inst_start();
    CHECK(gui_stops == 8 && stopped_reason == DBG_STEP);

    /* A GDB write watch must not re-enable the GUI's ignored read watch. */
    CHECK(change_breakpoint(2, watched_address, 1, true));
    mem_read_cpu(watched_address, false);
    CHECK(gui_stops == 8);
    mem_write_cpu(watched_address, 0xcd);
    debug_inst_start();
    CHECK(gui_stops == 9 && stopped_reason == DBG_WATCHPOINT_WRITE);
    debug_flag(DBG_IGNORE, false);

    /* BASIC's internal PC tracking must not consume a GDB data stop. */
    debug_enable_basic_mode(true, false);
    CHECK(change_breakpoint(2, DBG_BASIC_CURPC + 2, 1, true));
    mem_write_cpu(DBG_BASIC_CURPC + 2, 0);
    debug_inst_start();
    CHECK(gui_stops == 10 && stopped_reason == DBG_WATCHPOINT_WRITE);

    /* A connected client must not intercept GUI housekeeping or turn a
       declined breakpoint into a remote stop. No socket I/O is expected. */
    CHECK(change_breakpoint(2, DBG_BASIC_CURPC + 2, 1, false));
    socket_fd = (gdb_socket_t)0;
    debug_enable_basic_mode(true, true);
    debug_open(DBG_BASIC_RECONFIG, 0);
    CHECK(gui_stops == 11 && stopped_reason == DBG_BASIC_RECONFIG);
    mem_write_cpu(DBG_BASIC_CURPC + 2, 0);
    debug_inst_start();
    CHECK(gui_stops == 12 && stopped_reason == DBG_BASIC_CURPC_WRITE);
    debug_disable_basic_mode();
    debug_inst_fetch();
    CHECK(gui_stops == 13 && stopped_reason == DBG_BREAKPOINT);
    mem_read_cpu(watched_address, false);
    debug_inst_start();
    CHECK(gui_stops == 14 && stopped_reason == DBG_WATCHPOINT_READ);
    debug_flag(DBG_SOFT_COMMANDS, true);
    gdb_requested_step = debug.step = true;
    mem_write_cpu(DBG_PORT_RANGE + 0xff, CMD_SET_BREAKPOINT);
    CHECK(gui_stops == 15 && stopped_reason == DBG_PORT_RANGE + 0xff);
    CHECK(gdb_requested_step && debug.step && gdbstub_is_connected());
    CHECK(!is_stop(DBG_PORT_RANGE, CMD_DEBUG));
    CHECK(is_stop(DBG_PORT_RANGE + 0xff, CMD_DEBUG));
    CHECK(is_stop(DBG_PORT_RANGE + 0xff, CMD_ABORT));
    /* Arm a step between instruction start and fetch, as after Ctrl-C.
       Declining the breakpoint at the starting PC must leave it armed. */
    debug_clear_step();
    gdb_requested_step = false;
    debug_inst_start();
    gdb_requested_step = true;
    debug_step(DBG_STEP_IN, 0);
    debug_inst_fetch();
    CHECK(gui_stops == 16 && stopped_reason == DBG_BREAKPOINT);
    CHECK(gdb_requested_step && debug.step && !debug.stepAtBreakpoint);
    /* A loop can arrive at that very same PC after executing a full step. */
    debug_inst_start();
    CHECK(debug.stepAtBreakpoint);
    socket_fd = GDB_INVALID_SOCKET;
    debug_free();
    mem_free();
    puts("GDB/GUI memory watchpoint tests passed");
    return 0;
}
