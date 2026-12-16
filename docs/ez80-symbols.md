# CE program symbols in the Qt debugger

Run `make debug` in your CE toolchain project. For a program named `DEMO`,
keep `DEMO.8xp`, `DEMO.obj` and `DEMO.map` together in the output directory.
Use files from the same build. The debugger uses the linked addresses, so
they must match where the program runs on the calculator.

1. In **Disassembly**, enable **Equates → Autoload**.
2. Send `DEMO.8xp` to CEmu. Only the calculator program is transferred.
3. Use **Goto** to find a function such as `_main`. Set a breakpoint there
   and launch the program on the calculator.

After a successful program transfer, CEmu looks beside each `.8xp` for files
with the same base name, ignoring case. It prefers the linked ELF32 `.obj`,
falls back to the GNU linker `.map` if no symbols could be loaded, and also
reads matching `.inc` and `.lab` files. The next program transfer with Autoload
enabled replaces these automatic symbols.

Use **Equates → Load…** to add files manually, including shared equates or
older assembler maps. Manual files take precedence and remain in the debugger
configuration. **Refresh** rereads the files after a rebuild. **Clear Equates**
removes both manual and automatic symbols.

## Reading the disassembly

An entry such as `_inner (57 B):` marks a 57-byte function. A jump to
`_inner+$1D` targets the instruction 29 bytes from its start. You can paste
that expression into **Goto** or Ctrl-click it. The debugger also shows the
offset at the current PC and the navigation destination. Exact labels take
precedence over computed offsets.

CEmu reads function sizes from the ELF symbol table. For GNU maps it uses
the size of a `.text.NAME` input section when `NAME` starts at the same
address. Other symbols remain exact labels. A stripped file may have no
symbol table. Intermediate relocatable object files lack final addresses.

The [Lua debugger API](lua-scripting.md) uses the same symbols. For C source
lines, local variables and stack unwinding, open the same linked `.obj` in
[the CE toolchain's GDB](gdb-remote.md).
