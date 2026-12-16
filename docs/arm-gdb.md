# ARM coprocessor GDB server

CEmu can expose the SAMD21E18A coprocessor in Python-enabled calculator models
to a GDB client through the GDB Remote Serial Protocol. This is available when
the Qt build is compiled with `COPROC_DEBUG_SUPPORT`, which depends on CEmu's
general `DEBUG_SUPPORT`. Configuring CMake with
`-DCOPROC_DEBUG_SUPPORT=OFF` removes the server, command-line option, and
built-in debugger while leaving normal ARM emulation enabled.

In **Debug > ARM GDB Server**, choose a fixed port or **Automatic**, then
click **Apply**. The dialog shows the GDB connection command. A saved fixed
port starts on subsequent launches. With **Automatic**, CEmu picks a free
port when you apply the setting or open the built-in debugger. Disconnect
the current client before changing the listening port.

Run with `--no-settings` to apply GUI port changes for the current session
only. The command-line option overrides the saved port at startup:

```sh
CEmu --arm-gdb-port 3333
```

Choose a different port for the [eZ80 GDB server](gdb-remote.md).
For example, use `--arm-gdb-port 3333 --ez80-gdb-port 1234` to run both.

The server listens only on `127.0.0.1`. Connect with an ARM GDB build, loading
an ELF file from the same coprocessor firmware when symbols or source-level
debugging are needed:

```gdb
arm-none-eabi-gdb path/to/firmware.elf
(gdb) target remote 127.0.0.1:3333
```

Without a matching ELF file, registers, memory, instruction stepping, and
address breakpoints remain available, but GDB cannot show firmware symbols or
source lines.

The Qt build also includes a lightweight client under **Debug > ARM
Coprocessor Debugger**. It starts the local server if needed, and its **ARM
GDB Server** button opens the same port settings. The window provides CPU
register editing, run/halt/step/reset controls, Thumb
disassembly, virtual breakpoints, a hex/ASCII memory view, and a searchable
view of the modeled SAMD21 peripheral registers. It communicates through RSP
and exercises the same debugger interface as an external GDB client.

Opening the built-in debugger leaves the coprocessor running. Click **Halt**
to stop it and populate the debug views. The same button becomes **Continue**
while the coprocessor is halted. An external GDB client still stops the
target during its attach handshake.

The **Cycles** readout shows ARM execution cycles, including modeled wait
states. Click **Zero** while halted to measure cycles from the current stop.

**CPU and Disassembly** shows the instructions at the program counter when
the ARM target halts. Scroll past the top or bottom of the list to load
earlier or later instructions. Use **Go to Address** to browse flash or SRAM and
**Go to PC** to return. Right-click an instruction to toggle a virtual
breakpoint, show its bytes in **Memory**, or follow a direct branch target.

On the **Memory** tab, use **Go to Address** or page through flash and SRAM
while the ARM target is halted. SRAM edits are staged until **Apply** writes
the changed bytes and reads them back. Flash and individual words outside
flash and SRAM are shown read-only. Use **Peripherals** to edit supported
hardware registers. **Poll registers every 1 s** updates the CPU registers
and, when the **Peripherals** tab is selected, its automatic registers.

Only one client can be connected at a time. Detach an external GDB session
before opening the built-in debugger, or close the built-in debugger before
attaching externally.

The server supports the Cortex-M register set (`r0` through `r15` and `xpsr`),
memory reads and writes, continue, single-step, Ctrl-C interrupt, and virtual
software breakpoints. Virtual breakpoints do not modify the emulated flash and
up to 64 may be active at once.

Debugger memory reads do not change the emulated CPU or peripherals: reading
SysTick preserves COUNTFLAG, and reading SERCOM DATA peeks without consuming
input. Unsupported addresses return an RSP error; the built-in peripheral view
shows `<unavailable>` for registers not implemented in the current mode.

Stopping the remote target halts only the ARM coprocessor. The calculator's
eZ80 core and UI continue running, which matches the two-processor hardware but
can let the calculator-side Python app time out while the coprocessor is paused.
Detach GDB or continue the target to resume normal coprocessor execution.

The following monitor commands are available:

```gdb
(gdb) monitor help
(gdb) monitor info
(gdb) monitor reset
```

`monitor info` reports the emulated device, detected ARM bootloader identity,
and ARM cycle count. `monitor reset` resets and halts the coprocessor.
