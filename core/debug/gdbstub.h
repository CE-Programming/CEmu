#ifndef GDBSTUB_H
#define GDBSTUB_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Port zero requests an available loopback port. Returns the bound port or
   zero on failure. A failed change leaves the previous listener intact. */
uint16_t gdbstub_listen(uint16_t port);
void gdbstub_shutdown(void);
void gdbstub_poll(void);
bool gdbstub_on_debug(int reason, uint32_t addr);
bool gdbstub_is_connected(void);
bool gdbstub_step_pending(void);
int gdbstub_watch_mask(uint32_t addr);
void gdbstub_watch_access(uint32_t addr, bool write);
void gdbstub_handle_watch(void);

#ifdef __cplusplus
}
#endif

#endif
