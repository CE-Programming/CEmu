#include "emu.h"
#include "mem.h"
#include "asic.h"
#include "cpu.h"
#include "cert.h"
#include "coproc.h"
#include "keypad.h"
#include "os/os.h"
#include "defines.h"
#include "schedule.h"
#include "debug/debug.h"
#include "debug/gdbstub.h"

#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#define IMAGE_VERSION        UINT32_C(0xCECE001D)
#define IMAGE_VERSION_LEGACY UINT32_C(0xCECE001C)

void EMSCRIPTEN_KEEPALIVE emu_exit(void) {
    cpu_set_signal(CPU_SIGNAL_EXIT);
}

void EMSCRIPTEN_KEEPALIVE emu_reset(void) {
    asic_reset();
}

bool emu_save(emu_data_t type, const char *path) {
    FILE *file = NULL;
    bool success = false;

    if (mem.flash.block == NULL || mem.ram.block == NULL || path == NULL) {
        return false;
    }

    if ((file = fopen_utf8(path, "wb"))) {
        uint32_t version = IMAGE_VERSION;
        switch (type) {
            case EMU_DATA_IMAGE:
                success = fwrite(&version, sizeof version, 1, file) == 1 && asic_save(file);
                break;
            case EMU_DATA_ROM:
                success = fwrite(mem.flash.block, 1, mem.flash.size, file) == mem.flash.size;
                break;
            case EMU_DATA_RAM:
                success = fwrite(mem.ram.block, 1, SIZE_RAM, file) == SIZE_RAM;
                break;
        }
        fclose(file);
    }

    return success;
}

emu_state_t emu_load(emu_data_t type, const char *path) {
    uint32_t version;
    emu_state_t state = EMU_STATE_INVALID;
    FILE *file = NULL;

    if (!path) {
        return state;
    }

    if (type == EMU_DATA_IMAGE) {
        file = fopen_utf8(path, "rb");

        gui_console_printf("[CEmu] Loading Emulator Image...\n");

        if (!file) {
            gui_console_err_printf("[CEmu] Image file nonexistent.\n");
            goto rerr;
        }

        if (fread(&version, sizeof(version), 1, file) != 1) goto rerr;

        if (version != IMAGE_VERSION && version != IMAGE_VERSION_LEGACY) {
            gui_console_err_printf("[CEmu] Error in versioning.\n");
            goto rerr;
        }

        asic_free();
        asic_init();

        if (!asic_restore(file, version == IMAGE_VERSION)) {
            gui_console_err_printf("[CEmu] Error reading image.\n");
            goto rerr;
        }

        gui_console_printf("[CEmu] Loaded Emulator Image.\n");

        state = EMU_STATE_VALID;
    } else if (type == EMU_DATA_ROM) {
        bool gotType = false;
        uint16_t field_type;
        const uint8_t *outer;
        const uint8_t *current;
        const uint8_t *data;
        uint32_t outer_field_size;
        uint32_t data_field_size;
        ti_model_t model_id = TIMODEL_8384CE;
        emu_device_t device_type = TI84PCE;
        uint32_t offset;
        size_t size;

        gui_console_printf("[CEmu] Loading ROM Image...\n");

        file = fopen_utf8(path, "rb");

        if (!file) {
            gui_console_err_printf("[CEmu] ROM file nonexistent.\n");
            goto rerr;
        }

        if (fseek(file, 0L, SEEK_END) < 0) goto rerr;
        size = (size_t)ftell(file);
        if (size > SIZE_FLASH_MAX) {
            gui_console_err_printf("[CEmu] Invalid ROM size (%u bytes | max %u bytes)\n", (unsigned int)size, SIZE_FLASH_MAX);
            goto rerr;
        }
        rewind(file);

        asic_free();
        asic_init();

        /* Allocate FLASH memory */
        if (size < SIZE_FLASH_MIN) {
            mem.flash.size = SIZE_FLASH_MIN;
        } else {
            /* Round up to next power of 2 */
            uint32_t rounded = size - 1;
            rounded |= rounded >> 1;
            rounded |= rounded >> 2;
            rounded |= rounded >> 4;
            rounded |= rounded >> 8;
            rounded |= rounded >> 16;
            mem.flash.size = rounded + 1;
        }
        mem.flash.block = malloc(mem.flash.size);
        if (mem.flash.block == NULL) {
            gui_console_err_printf("[CEmu] Error allocating memory for ROM\n");
            goto rerr;
        }
        memset(mem.flash.block, 0xFF, mem.flash.size);

        if (fread(mem.flash.block, size, 1, file) != 1) {
            gui_console_err_printf("[CEmu] Error reading ROM image\n");
            goto rerr;
        }

        /* Parse certificate fields to determine model. */
        for (offset = 0x20000U; offset < 0x40000U; offset += 0x10000U) {
            outer = mem.flash.block;

            /* Outer 0x800(0) field. */
            if (cert_field_get(outer + offset, mem.flash.size - offset, &field_type, &outer, &outer_field_size)) break;
            if (field_type != 0x800F) continue;

            /* Inner 0x801(0) field: calculator model */
            if (cert_field_get(outer, outer_field_size, &field_type, &data, &data_field_size)) break;
            if (field_type != 0x8012 || (data[0] != TIMODEL_8384CE && data[0] != TIMODEL_82AEP)) break;
            model_id = (ti_model_t)data[0];

            /* Inner 0x802(0) field: skip. */
            data_field_size = outer_field_size - (data + data_field_size - outer);
            data = outer;
            if (cert_field_next(&data, &data_field_size)) break;
            current = data;
            if (cert_field_get(current, data_field_size, &field_type, &data, &data_field_size)) break;
            if (field_type != 0x8021) break;

            /* Inner 0x803(0) field: skip. */
            data_field_size = outer_field_size - (data + data_field_size - outer);
            data = current;
            if (cert_field_next(&data, &data_field_size)) break;
            current = data;
            if (cert_field_get(current, data_field_size, &field_type, &data, &data_field_size)) break;
            if (field_type != 0x8032) break;

            /* Inner 0x80A(0) field: skip. */
            data_field_size = outer_field_size - (data + data_field_size - outer);
            data = current;
            if (cert_field_next(&data, &data_field_size)) break;
            current = data;
            if (cert_field_get(current, data_field_size, &field_type, &data, &data_field_size)) break;
            if (field_type != 0x80A1) break;

            /* Inner 0x80C(0) field: keep. */
            data_field_size = outer_field_size - (data + data_field_size - outer);
            data = current;
            if (cert_field_next(&data, &data_field_size)) break;
            current = data;
            if (cert_field_get(current, data_field_size, &field_type, &data, &data_field_size)) break;
            if (field_type != 0x80C2) break;

            if (data[1] != 0 && data[1] != 1) break;
            const enum { DEVICE_84PCE=0, DEVICE_83PCE=1 } device_id = data[1];

            if (model_id == TIMODEL_82AEP && device_id == DEVICE_83PCE) {
                device_type = TI82AEP;
                gotType = true;
            } else if (model_id == TIMODEL_8384CE && device_id == DEVICE_84PCE) {
                device_type = TI84PCE;
                gotType = true;
            } else if (model_id == TIMODEL_8384CE && device_id == DEVICE_83PCE) {
                device_type = TI83PCE;
                gotType = true;
            } else {
                gui_console_err_printf("[CEmu] Got model<->device discrepency!?\n");
            }

            {
                static const uint16_t python_path[] = { 0x0330, 0x0430 };
                bool isPython = !cert_field_find_path(mem.flash.block + 0x3B0001, SIZE_FLASH_SECTOR_64K, python_path, 2, NULL, NULL);
                gui_console_printf("[CEmu] Info from cert: Device type = 0x%02X (%s). Model = 0x%02X (%s). Is Python? %s.\n",
                                   device_id, (device_id == DEVICE_84PCE) ? "84+CE-like" : "83PCE-like",
                                   model_id, (model_id == TIMODEL_8384CE) ? "CE" : "82AEP",
                                   isPython ? "Yes" : "No");
            }

            gui_console_printf("[CEmu] Loaded ROM Image.\n");
            break;
        }

        state = EMU_STATE_VALID;

        if (gotType) {
            set_device_type(device_type);
        } else {
            set_device_type(TI84PCE);
            gui_console_err_printf("[CEmu] Could not determine device device_type.\n");
            state = EMU_STATE_NOT_A_CE;
        }

        asic_reset();
    } else if (type == EMU_DATA_RAM) {
        size_t size;

        if (mem.ram.block == NULL) {
            gui_console_err_printf("[CEmu] Emulator inactive, cannot load RAM file.\n");
            goto rerr;
        }

        /* even if we error past this, it's still okay because the rom is valid */
        state = EMU_STATE_VALID;

        file = fopen_utf8(path, "rb");
        if (!file) {
            gui_console_err_printf("[CEmu] RAM file nonexistent.\n");
            goto rerr;
        }
        if (fseek(file, 0L, SEEK_END) < 0) goto rerr;
        size = (size_t)ftell(file);
        if (size > SIZE_RAM) {
            gui_console_err_printf("[CEmu] Invalid RAM size (%u bytes | max %u bytes)\n", (unsigned int)size, SIZE_RAM);
            goto rerr;
        }
        rewind(file);

        if (fread(mem.ram.block, 1, size, file) != size) {
            gui_console_err_printf("[CEmu] Error reading RAM image.\n", (unsigned int)size, SIZE_RAM);
            goto rerr;
        }

        gui_console_printf("[CEmu] Loaded RAM Image.\n");
    }
rerr:

    if (file) {
        fclose(file);
    }

    if (state == EMU_STATE_INVALID) {
        asic_free();
    }

    return state;
}

static bool emu_run_slice(uint64_t ticks) {
    uint8_t signals;
    bool stopped = false;
    sched.run_event_triggered = false;
    sched_repeat(SCHED_RUN, ticks);
#ifdef DEBUG_SUPPORT
    /* Poll once per run tick (normally 1 ms), not for every hardware event. */
    if (!(cpu_check_signals() & CPU_SIGNAL_EXIT)) {
        gdbstub_poll();
    }
#endif
    while (!((signals = cpu_clear_signals()) & CPU_SIGNAL_EXIT)) {
        if (signals & CPU_SIGNAL_ON_KEY) {
            keypad_on_check();
        }
        if (signals & CPU_SIGNAL_ANY_KEY) {
            keypad_any_check();
        }
        sched_process_pending_events();
        if (signals & CPU_SIGNAL_RESET) {
            gui_console_printf("[CEmu] Reset triggered.\n");
            asic_reset();
            stopped = true;
#ifdef DEBUG_SUPPORT
            gui_debug_open(DBG_READY, 0);
#endif
        }
        if (sched.run_event_triggered) {
            break;
        }
        cpu_execute();
    }
    return stopped || (signals & CPU_SIGNAL_EXIT);
}

void emu_run(uint64_t ticks) {
    if (!ticks) {
        (void)emu_run_slice(0);
        coproc_advance();
        return;
    }
    do {
        if (emu_run_slice(1)) {
            break;
        }
        /* CLOCK_RUN is normally 1 kHz. Refreshing the limit after each tick
         * lets the worker catch up concurrently without running ahead. */
        coproc_advance();
    } while (--ticks);
}

bool emu_set_run_rate(uint32_t rate) {
    return sched_set_clock(CLOCK_RUN, rate);
}

uint32_t emu_get_run_rate() {
    return sched_get_clock_rate(CLOCK_RUN);
}
