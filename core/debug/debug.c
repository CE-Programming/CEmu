#ifdef DEBUG_SUPPORT

#include "debug.h"
#include "gdbstub.h"
#include "../atomics.h"
#include "../mem.h"
#include "../emu.h"
#include "../cpu.h"
#include "../flash.h"
#include "../vat.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

debug_state_t debug;

typedef struct debug_atomics {
    _Atomic(int) flags;
    _Atomic(bool) open;
} debug_atomics_t;

static debug_atomics_t debug_atomics;

typedef struct debug_hit_counter_entry {
    uint32_t address;
    uint32_t references;
    uint64_t count;
    uint8_t state;
} debug_hit_counter_entry_t;

enum {
    HIT_COUNTER_EMPTY,
    HIT_COUNTER_ACTIVE,
    HIT_COUNTER_DELETED,
};

#define DBG_HIT_COUNTER_TABLE_SIZE (DBG_HIT_COUNTER_MAX * 2)
_Static_assert(DBG_HIT_COUNTER_TABLE_SIZE > 0 &&
               (DBG_HIT_COUNTER_TABLE_SIZE & (DBG_HIT_COUNTER_TABLE_SIZE - 1)) == 0,
               "hit counter table size must be a power of two");
static debug_hit_counter_entry_t hitCounters[DBG_HIT_COUNTER_TABLE_SIZE];
static size_t hitCounterCount;

static size_t debug_hit_counter_hash(uint32_t address) {
    return (address * UINT32_C(2654435761)) & (DBG_HIT_COUNTER_TABLE_SIZE - 1);
}

static debug_hit_counter_entry_t *debug_hit_counter_find(uint32_t address, bool insert) {
    size_t index = debug_hit_counter_hash(address);
    debug_hit_counter_entry_t *deleted = NULL;

    for (size_t probe = 0; probe < DBG_HIT_COUNTER_TABLE_SIZE; probe++) {
        debug_hit_counter_entry_t *entry = &hitCounters[index];
        if (entry->state == HIT_COUNTER_EMPTY) {
            return insert ? (deleted ? deleted : entry) : NULL;
        }
        if (entry->state == HIT_COUNTER_ACTIVE && entry->address == address) {
            return entry;
        }
        if (!deleted && entry->state == HIT_COUNTER_DELETED) {
            deleted = entry;
        }
        index = (index + 1) & (DBG_HIT_COUNTER_TABLE_SIZE - 1);
    }
    return insert ? deleted : NULL;
}

typedef struct basic_source_breakpoint {
    char program[9];
    uint16_t begin, end;
} basic_source_breakpoint_t;

#define DBG_BASIC_BREAKPOINT_MAX 256
static basic_source_breakpoint_t basicBreakpoints[DBG_BASIC_BREAKPOINT_MAX];
static size_t basicBreakpointCount;

static bool debug_basic_breakpoint_hit(uint32_t *offset) {
    char program[10];
    if (!debug_get_executing_basic_prgm(program)) {
        return false;
    }
    const uint32_t current = mem_peek_long(DBG_BASIC_CURPC) - mem_peek_long(DBG_BASIC_BEGPC);
    for (size_t i = 0; i < basicBreakpointCount; i++) {
        const basic_source_breakpoint_t *breakpoint = &basicBreakpoints[i];
        if (current >= breakpoint->begin && current <= breakpoint->end &&
            !memcmp(program, breakpoint->program, sizeof breakpoint->program)) {
            *offset = current;
            return true;
        }
    }
    return false;
}

void debug_init(void) {
    debug_clear_step();
    debug.stackIndex = debug.stackSize = 0;
    debug.stack = (debug_stack_entry_t*)calloc(DBG_STACK_SIZE, sizeof(debug_stack_entry_t));
    debug.addr = (uint8_t*)calloc(DBG_ADDR_SIZE, sizeof(uint8_t));
    debug.port = (uint8_t*)calloc(DBG_PORT_SIZE, sizeof(uint8_t));
    debug.bufPos = debug.bufErrPos = 0;
    memset(hitCounters, 0, sizeof hitCounters);
    hitCounterCount = 0;
    basicBreakpointCount = 0;
    debug_atomics.open = false;
    debug_disable_basic_mode();
    gui_console_printf("[CEmu] Initialized Debugger...\n");
}

void debug_free(void) {
    gdbstub_shutdown();
    free(debug.stack);
    free(debug.addr);
    free(debug.port);
    gui_console_printf("[CEmu] Freed Debugger.\n");
}

bool debug_hit_counter_add(uint32_t address, uint64_t *count) {
    address &= 0xFFFFFF;
    debug_hit_counter_entry_t *entry = debug_hit_counter_find(address, false);
    if (entry) {
        if (entry->references == UINT32_MAX) {
            return false;
        }
        entry->references++;
    } else {
        if (hitCounterCount >= DBG_HIT_COUNTER_MAX) {
            return false;
        }
        entry = debug_hit_counter_find(address, true);
        if (!entry) {
            return false;
        }
        entry->address = address;
        entry->references = 1;
        entry->count = 0;
        entry->state = HIT_COUNTER_ACTIVE;
        hitCounterCount++;
    }

    debug.addr[address] |= DBG_MASK_COUNT;
    if (count) {
        *count = entry->count;
    }
    return true;
}

bool debug_hit_counter_get(uint32_t address, uint64_t *count) {
    debug_hit_counter_entry_t *entry = debug_hit_counter_find(address & 0xFFFFFF, false);
    if (!entry) {
        return false;
    }
    if (count) {
        *count = entry->count;
    }
    return true;
}

bool debug_hit_counter_remove(uint32_t address, uint64_t *count) {
    address &= 0xFFFFFF;
    debug_hit_counter_entry_t *entry = debug_hit_counter_find(address, false);
    if (!entry) {
        return false;
    }
    if (count) {
        *count = entry->count;
    }
    if (--entry->references == 0) {
        debug.addr[address] &= ~DBG_MASK_COUNT;
        entry->state = HIT_COUNTER_DELETED;
        hitCounterCount--;
    }
    return true;
}

size_t debug_hit_counter_snapshot(debug_hit_counter_snapshot_t *counters, size_t capacity) {
    size_t written = 0;
    for (size_t index = 0; index < DBG_HIT_COUNTER_TABLE_SIZE; index++) {
        const debug_hit_counter_entry_t *entry = &hitCounters[index];
        if (entry->state != HIT_COUNTER_ACTIVE) {
            continue;
        }
        if (counters && written < capacity) {
            counters[written].address = entry->address;
            counters[written].count = entry->count;
        }
        written++;
    }
    return written;
}

bool debug_is_open(void) {
    return atomic_load_explicit(&debug_atomics.open, memory_order_relaxed);
}

int debug_get_flags(void) {
    return atomic_load_explicit(&debug_atomics.flags, memory_order_relaxed);
}

static bool gdb_owns_stop(int reason, uint32_t addr) {
    int mask;
    switch (reason) {
        case DBG_BREAKPOINT: mask = DBG_MASK_EXEC; break;
        case DBG_WATCHPOINT_READ: mask = DBG_MASK_READ; break;
        case DBG_WATCHPOINT_WRITE: mask = DBG_MASK_WRITE; break;
        default: return false;
    }
    return (debug.addr[addr] & DBG_MASK_GDB) && (gdbstub_watch_mask(addr) & mask);
}

/* The GUI checks its rows and Lua conditions while the CPU thread waits in
   gui_debug_open. Only an accepted trigger should stop the remote client. */
static bool forwardToGdb;

bool debug_forward_to_gdb(void) {
    forwardToGdb = gdbstub_is_connected();
    return forwardToGdb;
}

/* Return true only if GDB handled this event and chose how to resume. */
static bool dispatch_debug_event(int reason, uint32_t data) {
    /* GUI filters must not suppress GDB's own stops, including software steps. */
    const bool gdbStop = gdb_owns_stop(reason, data);
    if (debug.basicMode && !gdbStop) {
        if (reason == DBG_WATCHPOINT_WRITE) {
            if (data == DBG_BASIC_CURPC+2) {
                if (debug.basicDeferPC) {
                    return false;
                }
                reason = DBG_BASIC_CURPC_WRITE;
            } else if (data == DBG_BASIC_BEGPC+2) {
                /* in the case where the program is returning from a subprogram, the updates
                   to the pc haven't finished yet on endpc or program name, so defer to the
                   program name write */
                debug.basicDeferPC = true;
                reason = DBG_BASIC_BEGPC_WRITE;
            } else if (data == DBG_BASIC_ENDPC+2) {
                debug.basicDeferPC = false;
                reason = DBG_BASIC_ENDPC_WRITE;
            } else if (data == DBG_BASIC_BASIC_PROG+8) {
                debug.basicDeferPC = false;
                reason = DBG_BASIC_BASIC_PROG_WRITE;
            }
        }
        if (reason == DBG_WATCHPOINT_READ) {
            if (data == DBG_BASIC_SYSHOOKFLAG2) {
                debug.basicDeferPC = false;
                /* verify basic program execution */
                if ((mem_peek_byte(DBG_BASIC_NEWDISPF) & DBG_BASIC_PROGEXECUTING_BIT) &&
                    (mem_peek_byte(DBG_BASIC_CMDFLAGS) & DBG_BASIC_CMDEXEC_BIT)) {

                    /* check current pc for instruction "bit 1,(iy+$36)" */
                    static const uint8_t instr[] = { 0xFD, 0xCB, 0x36, 0x4E };
                    const void *ptr = phys_mem_ptr(cpu.registers.PC - sizeof(instr), sizeof(instr));
                    if(ptr && !memcmp(ptr, instr, sizeof(instr))) {
                        debug.basicLastHookPC = cpu.registers.PC;
                        reason = DBG_BASIC_CURPC_WRITE;
                    }
                } else {
                    return false;
                }
            }
        }
        uint32_t basicBreakpointOffset;
        if (reason == DBG_BASIC_CURPC_WRITE && debug_basic_breakpoint_hit(&basicBreakpointOffset)) {
            reason = DBG_BASIC_BREAKPOINT;
            data = basicBreakpointOffset;
        } else if (debug.stepBasic && (reason == DBG_BASIC_CURPC_WRITE || reason == DBG_BASIC_BASIC_PROG_WRITE)) {
            uint32_t offset = mem_peek_long(DBG_BASIC_CURPC) - mem_peek_long(DBG_BASIC_BEGPC);
            /* Allow self-looping with Step In, but only if the hook PC is the same as what was stepped from */
            bool inRange = offset >= (uint32_t)debug.stepBasicBegin + (!debug.stepBasicNext && debug.basicLastHookPC == debug.stepBasicFromPC) &&
                           offset <= (uint32_t)debug.stepBasicEnd &&
                           !strncmp(debug.stepBasicPrgm, phys_mem_ptr(DBG_BASIC_BASIC_PROG, 9), 9);
            if (!inRange ^ debug.stepBasicNext) {
                reason = DBG_BASIC_STEP;
            }
        }

        if (!debug.basicModeLive && reason > DBG_BASIC_LIVE_START && reason < DBG_BASIC_LIVE_END &&
            !(reason == DBG_BASIC_BASIC_PROG_WRITE && basicBreakpointCount)) {
            return false;
        }
    }

    if (!gdbStop && (debug_get_flags() & DBG_IGNORE) &&
        ((reason >= DBG_BREAKPOINT && reason <= DBG_REG_WRITE) || reason == DBG_BASIC_BREAKPOINT)) {
        return false;
    }

    debug_clear_step();

    debug.cpuCycles = cpu.cycles;
    debug.cpuNext = cpu.next;
    debug.cpuBaseCycles = cpu.baseCycles;
    debug.cpuHaltCycles = cpu.haltCycles;
    debug.totalCycles += sched_total_cycles();
    debug.dmaCycles += cpu.dmaCycles;
    debug.flashCacheMisses = cpu.flashCacheMisses;
    debug.flashTotalAccesses = cpu.flashTotalAccesses;
    debug.flashWaitStates = flash.waitStates;
    debug.flashDelayCycles = cpu.flashDelayCycles;

    debug_atomics.open = true;
    bool stopped;
    if (!gdbStop && ((reason >= DBG_BREAKPOINT && reason <= DBG_REG_WRITE) ||
                     reason == DBG_BASIC_BREAKPOINT || reason == DBG_BASIC_STEP)) {
        forwardToGdb = false;
        gui_debug_open(reason, data);
        stopped = forwardToGdb && gdbstub_on_debug(reason, data);
    } else {
        stopped = gdbstub_on_debug(reason, data);
        if (!stopped) {
            gui_debug_open(reason, data);
        }
    }
    debug_atomics.open = false;

    cpu.next = debug.cpuNext;
    cpu.cycles = debug.cpuCycles;
    cpu.baseCycles = debug.cpuBaseCycles;
    cpu.haltCycles = debug.cpuHaltCycles;
    debug.dmaCycles -= cpu.dmaCycles;
    debug.totalCycles -= sched_total_cycles();
    cpu.flashCacheMisses = debug.flashCacheMisses;
    cpu.flashTotalAccesses = debug.flashTotalAccesses;
    cpu.flashDelayCycles = debug.flashDelayCycles;
    return stopped;
}

void debug_open(int reason, uint32_t data) {
    if ((cpu_check_signals() & CPU_SIGNAL_EXIT) || debug_is_open()) {
        return;
    }
    /* A step armed at a watchpoint or interrupt can encounter a GUI breakpoint
       before executing anything. Only a step deferred by debug_inst_start
       has already reached its destination when that breakpoint is skipped. */
    const bool stepComplete = (reason == DBG_BREAKPOINT && debug.stepAtBreakpoint) ||
                              reason == DBG_WATCHPOINT_READ || reason == DBG_WATCHPOINT_WRITE;
    if (!dispatch_debug_event(reason, data) && gdbstub_step_pending()) {
        if (stepComplete) {
            dispatch_debug_event(DBG_STEP, cpu.registers.PC);
        } else {
            debug.step = true;
        }
    }
}

static bool reg_bit_get(const uint64_t mask, const unsigned id) {
    return (id < 64) && ((mask >> id) & 1u);
}

static void reg_bit_set(uint64_t *mask, const unsigned id, const bool set) {
    if (id >= 64) { return; }
    if (set) {
        *mask |= (1ull << id);
    } else {
        *mask &= ~(1ull << id);
    }
}

#define BIT(x) (1ull << (x))
static const uint64_t dbg_reg_trigger_mask[DBG_REG_COUNT] = {
    [DBG_REG_A]   = BIT(DBG_REG_A)  | BIT(DBG_REG_AF),
    [DBG_REG_F]   = BIT(DBG_REG_F)  | BIT(DBG_REG_AF),
    [DBG_REG_AF]  = BIT(DBG_REG_AF) | BIT(DBG_REG_A)  | BIT(DBG_REG_F),

    [DBG_REG_B]   = BIT(DBG_REG_B)  | BIT(DBG_REG_BC),
    [DBG_REG_C]   = BIT(DBG_REG_C)  | BIT(DBG_REG_BC),
    [DBG_REG_BC]  = BIT(DBG_REG_BC) | BIT(DBG_REG_B)  | BIT(DBG_REG_C),

    [DBG_REG_D]   = BIT(DBG_REG_D)  | BIT(DBG_REG_DE),
    [DBG_REG_E]   = BIT(DBG_REG_E)  | BIT(DBG_REG_DE),
    [DBG_REG_DE]  = BIT(DBG_REG_DE) | BIT(DBG_REG_D)  | BIT(DBG_REG_E),

    [DBG_REG_H]   = BIT(DBG_REG_H)  | BIT(DBG_REG_HL),
    [DBG_REG_L]   = BIT(DBG_REG_L)  | BIT(DBG_REG_HL),
    [DBG_REG_HL]  = BIT(DBG_REG_HL) | BIT(DBG_REG_H)  | BIT(DBG_REG_L),

    [DBG_REG_IXH] = BIT(DBG_REG_IXH) | BIT(DBG_REG_IX),
    [DBG_REG_IXL] = BIT(DBG_REG_IXL) | BIT(DBG_REG_IX),
    [DBG_REG_IX]  = BIT(DBG_REG_IX)  | BIT(DBG_REG_IXH) | BIT(DBG_REG_IXL),

    [DBG_REG_IYH] = BIT(DBG_REG_IYH) | BIT(DBG_REG_IY),
    [DBG_REG_IYL] = BIT(DBG_REG_IYL) | BIT(DBG_REG_IY),
    [DBG_REG_IY]  = BIT(DBG_REG_IY)  | BIT(DBG_REG_IYH) | BIT(DBG_REG_IYL),

    [DBG_REG_AP]  = BIT(DBG_REG_AP)  | BIT(DBG_REG_AFP),
    [DBG_REG_FP]  = BIT(DBG_REG_FP)  | BIT(DBG_REG_AFP),
    [DBG_REG_AFP] = BIT(DBG_REG_AFP) | BIT(DBG_REG_AP)  | BIT(DBG_REG_FP),

    [DBG_REG_BP]  = BIT(DBG_REG_BP)  | BIT(DBG_REG_BCP),
    [DBG_REG_CP]  = BIT(DBG_REG_CP)  | BIT(DBG_REG_BCP),
    [DBG_REG_BCP] = BIT(DBG_REG_BCP) | BIT(DBG_REG_BP)  | BIT(DBG_REG_CP),

    [DBG_REG_DP]  = BIT(DBG_REG_DP)  | BIT(DBG_REG_DEP),
    [DBG_REG_EP]  = BIT(DBG_REG_EP)  | BIT(DBG_REG_DEP),
    [DBG_REG_DEP] = BIT(DBG_REG_DEP) | BIT(DBG_REG_DP)  | BIT(DBG_REG_EP),

    [DBG_REG_HP]  = BIT(DBG_REG_HP)  | BIT(DBG_REG_HLP),
    [DBG_REG_LP]  = BIT(DBG_REG_LP)  | BIT(DBG_REG_HLP),
    [DBG_REG_HLP] = BIT(DBG_REG_HLP) | BIT(DBG_REG_HP)  | BIT(DBG_REG_LP),

    [DBG_REG_SPS]   = BIT(DBG_REG_SPS),
    [DBG_REG_SPL]   = BIT(DBG_REG_SPL),
    [DBG_REG_PC]    = BIT(DBG_REG_PC),
    [DBG_REG_I]     = BIT(DBG_REG_I),
    [DBG_REG_R]     = BIT(DBG_REG_R),
    [DBG_REG_MBASE] = BIT(DBG_REG_MBASE),
};

uint32_t debug_norm_reg_value(const unsigned regID, const uint32_t value) {
    switch (regID) {
        // 8 bit regs
        case DBG_REG_A: case DBG_REG_F: case DBG_REG_B: case DBG_REG_C:
        case DBG_REG_D: case DBG_REG_E: case DBG_REG_H: case DBG_REG_L:
        case DBG_REG_IXH: case DBG_REG_IXL: case DBG_REG_IYH: case DBG_REG_IYL:
        case DBG_REG_AP: case DBG_REG_FP: case DBG_REG_BP: case DBG_REG_CP:
        case DBG_REG_DP: case DBG_REG_EP: case DBG_REG_HP: case DBG_REG_LP:
        case DBG_REG_R: case DBG_REG_MBASE:
            return value & 0xFFu;
        // 16 bit regs
        case DBG_REG_AF: case DBG_REG_AFP: case DBG_REG_SPS: case DBG_REG_I:
            return value & 0xFFFFu;
        // 24 bit regs
        case DBG_REG_BC: case DBG_REG_BCP: case DBG_REG_DE: case DBG_REG_DEP:
        case DBG_REG_HL: case DBG_REG_HLP: case DBG_REG_IX: case DBG_REG_IY:
        case DBG_REG_SPL: case DBG_REG_PC:
            return value & 0xFFFFFFu;
        default:
            return value;
    }
}

void debug_reg_watch(const unsigned regID, const int mask, const bool set) {
    if (mask & DBG_MASK_READ) {
        reg_bit_set(&debug.reg_watch_r, regID, set);
    }

    if (mask & DBG_MASK_WRITE) {
        reg_bit_set(&debug.reg_watch_w, regID, set);
    }
}

int debug_reg_get_mask(const unsigned regID) {
    int mask = 0;

    if (reg_bit_get(debug.reg_watch_r, regID)) {
        mask |= DBG_MASK_READ;
    }

    if (reg_bit_get(debug.reg_watch_w, regID)) {
        mask |= DBG_MASK_WRITE;
    }

    return mask;
}

void debug_touch_reg_read(const unsigned regID) {
    if (unlikely(debug.reg_watch_r & dbg_reg_trigger_mask[regID])) {
        debug_open(DBG_REG_READ, regID);
    }
}

void debug_touch_reg_write(const unsigned regID, const uint32_t oldValue, const uint32_t new_value) {
    if (unlikely(debug.reg_watch_w & dbg_reg_trigger_mask[regID])) {
        const uint32_t old_v = debug_norm_reg_value(regID, oldValue);
        const uint32_t new_v = debug_norm_reg_value(regID, new_value);
        if (old_v != new_v) {
            debug_open(DBG_REG_WRITE, regID);
        }
    }
}

void debug_watch(uint32_t addr, int mask, bool set) {
    addr &= 0xFFFFFF;
    if (set) {
        debug.addr[addr] |= mask;
    } else {
        debug.addr[addr] &= ~mask;
    }
}

void debug_ports(uint16_t addr, int mask, bool set) {
    addr &= 0xFFFF;
    if (set) {
        debug.port[addr] |= mask;
    } else {
        debug.port[addr] &= ~mask;
    }
}

void debug_flag(int mask, bool set) {
    if (set) {
        debug_atomics.flags |= mask;
    } else {
        debug_atomics.flags &= ~mask;
    }
}

void debug_step(int mode, uint32_t addr) {
    switch (mode) {
        case DBG_STEP_IN:
            debug.step = true;
            break;
        case DBG_STEP_OVER:
            debug.step = true;
            debug.stepOver = true;
            break;
        case DBG_STEP_OUT:
            gui_debug_close();
            debug.stepOut = debug.stackIndex;
            break;
        case DBG_STEP_NEXT:
        case DBG_RUN_UNTIL:
            gui_debug_close();
            debug.tempExec = addr;
            break;
        case DBG_UNTIL_RET:
            gui_debug_close();
            debug.untilRet = true;
            debug.untilRetBase = cpu_address_mode(cpu.registers.stack[cpu.L].hl, cpu.L);
            debug.untilRetIndex = debug.stackIndex;
            break;
        case DBG_BASIC_STEP_IN:
        case DBG_BASIC_STEP_NEXT:
            gui_debug_close();
            debug.stepBasic = true;
            debug.stepBasicNext = (mode == DBG_BASIC_STEP_NEXT);
            debug.stepBasicFromPC = debug.basicLastHookPC;
            debug.stepBasicBegin = addr;
            debug.stepBasicEnd = addr >> 16;
            debug_get_executing_basic_prgm(debug.stepBasicPrgm);
            break;
    }
}

void debug_clear_step(void) {
    debug.step = debug.stepOver = debug.stepAtBreakpoint = false;
    debug.tempExec = debug.stepOut = ~0u;
    debug.untilRet = false;
    debug.untilRetBase = 0;
    debug.untilRetIndex = 0;
}

void debug_until_ret_handle_indirect_jump(const uint32_t target, const uint32_t currentSp) {
    const debug_stack_entry_t *e = &debug.stack[debug.untilRetIndex];

    if (!(e->mode == cpu.L &&
          /* only consider frames above current SP baseline */
          e->stack >= debug.untilRetBase &&
          /* target must also match the frame's retAddr window */
          (target - e->retAddr) <= e->range &&
          /* SP restored to precall value, or frame popped */
          (currentSp == e->stack || e->popped))) {
        return;
    }

    const uint32_t len = 1 + (cpu.PREFIX != 0);
    const uint32_t start = cpu_mask_mode(
        cpu.registers.PC - (len + (cpu.SUFFIX ? 1u : 0u)),
        cpu.ADL);

    cpu.registers.PC = start;

    debug_open(DBG_STEP, cpu.registers.PC);
}

void debug_clear_basic_step(void) {
    debug.stepBasic = false;
    debug.stepBasicNext = false;
}

void debug_inst_start(void) {
    const bool gdbWatch = debug.gdbWatch;
    if (unlikely(gdbWatch)) {
        gdbstub_handle_watch();
    }
    uint32_t pc = cpu.registers.PC;
    debug.addr[pc] |= DBG_INST_START_MARKER;
    /* A step armed at this watchpoint must execute the next instruction first. */
    if (unlikely(debug.step) && !gdbWatch) {
        int flags = debug.addr[pc];
        if (debug_get_flags() & DBG_IGNORE) {
            flags &= ~DBG_MASK_EXEC;
        }
        if (unlikely(flags & DBG_MASK_GDB)) {
            flags |= gdbstub_watch_mask(pc);
        }
        if (flags & DBG_MASK_EXEC) {
            debug.stepAtBreakpoint = true;
        } else if (pc != debug.tempExec) {
            debug.step = debug.stepOver = false;
            debug_open(DBG_STEP, cpu.registers.PC);
        }
    }
}

void debug_inst_fetch(void) {
    uint32_t pc = cpu.registers.PC;
    uint8_t flags = debug.addr[pc] |= DBG_INST_MARKER;
    if (unlikely(flags & DBG_MASK_GDB)) {
        flags |= gdbstub_watch_mask(pc);
    }
    if (unlikely(flags & (DBG_MASK_EXEC | DBG_MASK_COUNT))) {
        if (flags & DBG_MASK_COUNT) {
            debug_hit_counter_entry_t *entry = debug_hit_counter_find(pc, false);
            if (likely(entry)) {
                entry->count++;
            }
        }
        if (flags & DBG_MASK_EXEC) {
            debug_open(DBG_BREAKPOINT, pc);
            return;
        }
    }
    if (unlikely(pc == debug.tempExec)) {
        debug_open(DBG_STEP, pc);
    }
}

void debug_inst_repeat(void) {
    if (unlikely(debug.gdbWatch)) {
        gdbstub_handle_watch();
        return; /* A newly armed step must execute the next block iteration. */
    }
    if (unlikely(debug.step)) {
        if (debug.stepOver) {
            gui_debug_close();
        } else {
            debug.step = false;
            debug_open(DBG_STEP, cpu.registers.PC);
        }
    }
}

void debug_record_call(uint32_t retAddr, bool mode) {
    uint32_t stack = cpu_address_mode(cpu.registers.stack[mode].hl, mode);
    uint32_t index = (debug.stackIndex + 1) & DBG_STACK_MASK;
    debug_stack_entry_t *entry = &debug.stack[index];
    entry->mode = mode;
    entry->popped = false;
    entry->stack = stack;
    entry->retAddr = retAddr;
    entry->range = 1;
    debug.stackIndex = index;
    if (debug.stackSize < DBG_STACK_SIZE) {
        debug.stackSize++;
    }
    if (debug.stepOver) {
        gui_debug_close();
        debug.step = debug.stepOver = false;
        debug.stepOut = index;
    }
}

void debug_record_ret(uint32_t retAddr, bool mode) {
    uint32_t stack = cpu_address_mode(cpu.registers.stack[mode].hl, mode),
        index = debug.stackIndex, size = debug.stackSize;
    debug_stack_entry_t *entry;
    bool found = false, stepOut = false, stepOutMatch;
    while (size--) {
        stepOutMatch = index == debug.stepOut;
        entry = &debug.stack[index];
        index = (index - 1) & DBG_STACK_MASK;
        if (mode == entry->mode && (stack == entry->stack || entry->popped) &&
            retAddr - entry->retAddr <= entry->range) {
            debug.stackIndex = index;
            debug.stackSize = size;
            found = true;
        } else if (found) {
            break;
        }
        stepOut |= stepOutMatch;
    }
    if (found && stepOut) {
        debug.step = true;
        debug.stepOut = ~0u;
    }
}

void debug_set_pc(uint32_t addr) {
    cpu_flush(addr, cpu.ADL);
}

/* internal breakpoints not visible in gui */
/* the gui should automatically update breakpoints, so it should be */
/* fine if asm or C also uses these addresses */
void debug_enable_basic_mode(bool fetches, bool live) {
    debug.basicMode = true;
    debug.basicModeLive = live;
    debug_watch(DBG_BASIC_BEGPC+2, DBG_MASK_WRITE, fetches);
    debug_watch(DBG_BASIC_CURPC+2, DBG_MASK_WRITE, fetches);
    //debug_watch(DBG_BASIC_ENDPC+2, DBG_MASK_WRITE, fetches);
    debug_watch(DBG_BASIC_BASIC_PROG+8, DBG_MASK_WRITE, fetches);
    debug_watch(DBG_BASIC_SYSHOOKFLAG2, DBG_MASK_READ, !fetches);
}

void debug_disable_basic_mode(void) {
    debug.basicMode = false;
    debug.basicModeLive = false;
    debug_clear_basic_step();
    debug_watch(DBG_BASIC_BEGPC+2, DBG_MASK_WRITE, false);
    debug_watch(DBG_BASIC_CURPC+2, DBG_MASK_WRITE, false);
    //debug_watch(DBG_BASIC_ENDPC+2, DBG_MASK_WRITE, false);
    debug_watch(DBG_BASIC_BASIC_PROG+8, DBG_MASK_WRITE, false);
    debug_watch(DBG_BASIC_SYSHOOKFLAG2, DBG_MASK_READ, false);
}

bool debug_get_executing_basic_prgm(char *name) {
    if (name == NULL) {
        return false;
    }

    /* check if a basic program is executing */
    if ((mem_peek_byte(DBG_BASIC_NEWDISPF) & DBG_BASIC_PROGEXECUTING_BIT) &&
        (mem_peek_byte(DBG_BASIC_CMDFLAGS) & DBG_BASIC_CMDEXEC_BIT)) {

        /* return the executing program */
        virt_mem_cpy(name, DBG_BASIC_BASIC_PROG, 9);
        name[9] = '\0';

        return true;
    } else {
        return false;
    }
}

bool debug_basic_breakpoint_set(const char program[9], uint16_t begin, uint16_t end, bool set) {
    if (program == NULL || begin > end) {
        return false;
    }
    for (size_t i = 0; i < basicBreakpointCount; i++) {
        basic_source_breakpoint_t *breakpoint = &basicBreakpoints[i];
        if (begin == breakpoint->begin && end == breakpoint->end &&
            !memcmp(program, breakpoint->program, sizeof breakpoint->program)) {
            if (!set) {
                basicBreakpoints[i] = basicBreakpoints[--basicBreakpointCount];
            }
            return true;
        }
    }
    if (!set) {
        return true;
    }
    if (basicBreakpointCount == DBG_BASIC_BREAKPOINT_MAX) {
        return false;
    }
    basic_source_breakpoint_t *breakpoint = &basicBreakpoints[basicBreakpointCount++];
    memcpy(breakpoint->program, program, sizeof breakpoint->program);
    breakpoint->begin = begin;
    breakpoint->end = end;
    return true;
}

void debug_basic_breakpoint_clear_program(const char program[9]) {
    if (program == NULL) {
        return;
    }
    for (size_t i = 0; i < basicBreakpointCount;) {
        if (!memcmp(program, basicBreakpoints[i].program, sizeof basicBreakpoints[i].program)) {
            basicBreakpoints[i] = basicBreakpoints[--basicBreakpointCount];
        } else {
            i++;
        }
    }
}

void debug_basic_breakpoint_clear_all(void) {
    basicBreakpointCount = 0;
}

#endif
