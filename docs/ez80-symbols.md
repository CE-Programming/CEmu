# CE program symbols in the Qt debugger

Run `make debug` in your CE toolchain project. For a program named `DEMO`,
keep `DEMO.8xp`, `DEMO.obj` and `DEMO.map` together in the output directory.
Use files from the same build. The debugger uses the linked addresses, so
they must match where the program runs on the calculator.

Use **Equates → Load…** to add files manually, including shared equates or
older assembler maps.

A stripped file may have no
symbol table. Intermediate relocatable object files lack final addresses.

The [Lua debugger API](lua-scripting.md) uses the same symbols. For C source
lines, local variables and stack unwinding, open the same linked `.obj` in
[the CE toolchain's GDB](gdb-remote.md).
