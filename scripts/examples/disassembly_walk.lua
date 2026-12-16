-- Decode instructions starting at the current PC without changing execution state.
-- Load a linked .obj or GNU .map in Equates to see function sizes and offsets.
local address = cpu.registers.PC
local instructionCount = 12

for _ = 1, instructionCount do
    local instruction = dbg.disasm(address, true)
    local annotation = ""
    if instruction.functionName then
        annotation = string.format("  ; %s+$%X (%d B)", instruction.functionName,
                                   instruction.functionOffset, instruction.functionSize)
    end
    print(string.format("%06X  %-12s %s%s",
                        instruction.address, instruction.bytes, instruction.text, annotation))
    if instruction.next == address then
        cErr("Decoder did not advance at", string.format("%06X", address))
        break
    end
    address = instruction.next
end
