#include "armdisassemblywidget.h"

#include <QtCore/QEvent>
#include <QtCore/QtEndian>
#include <QtGui/QFontDatabase>
#include <QtGui/QTextBlock>
#include <QtWidgets/QMenu>
#include <QtWidgets/QScrollBar>

#include <capstone.h>

#include <algorithm>
#include <limits>
#include <memory>

namespace {

class ThumbDecoder {
public:
    ThumbDecoder() {
        const auto mode = static_cast<cs_mode>(CS_MODE_THUMB | CS_MODE_MCLASS);
        if (cs_open(CS_ARCH_ARM, mode, &m_handle) == CS_ERR_OK) {
            cs_option(m_handle, CS_OPT_DETAIL, CS_OPT_ON);
            m_instruction = cs_malloc(m_handle);
        }
    }

    ~ThumbDecoder() {
        if (m_instruction) cs_free(m_instruction, 1);
        if (m_handle) cs_close(&m_handle);
    }

    ThumbDecoder(const ThumbDecoder &) = delete;
    ThumbDecoder &operator=(const ThumbDecoder &) = delete;

    bool isAvailable() const { return m_instruction != nullptr; }

    const cs_insn *decode(const uint8_t *bytes, size_t width, uint64_t address) const {
        size_t remaining = width;
        if (!cs_disasm_iter(m_handle, &bytes, &remaining, &address, m_instruction) || remaining) {
            return nullptr;
        }
        return m_instruction;
    }

    std::optional<quint32> branchTarget(const cs_insn &instruction) const {
        if (instruction.detail && cs_insn_group(m_handle, &instruction, ARM_GRP_BRANCH_RELATIVE)) {
            const cs_arm &arm = instruction.detail->arm;
            for (unsigned int index = 0; index < arm.op_count; ++index) {
                if (arm.operands[index].type == ARM_OP_IMM) {
                    return static_cast<quint32>(arm.operands[index].imm);
                }
            }
        }
        return std::nullopt;
    }

    bool isControlFlow(const cs_insn &instruction) const {
        return cs_insn_group(m_handle, &instruction, CS_GRP_JUMP) ||
               cs_insn_group(m_handle, &instruction, CS_GRP_CALL) ||
               cs_insn_group(m_handle, &instruction, CS_GRP_RET);
    }

private:
    csh m_handle = 0;
    cs_insn *m_instruction = nullptr;
};

QString displayAddress(quint32 address) {
    return QStringLiteral("0x%1").arg(address, 8, 16, QLatin1Char('0'));
}

} // namespace

ArmDisassemblyWidget::ArmDisassemblyWidget(QWidget *parent) : DataWidget(parent, AsmSyntax::Thumb) {
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setReadOnly(true);
    setUndoRedoEnabled(false);
    setLineWrapMode(QPlainTextEdit::NoWrap);
    connect(this, &QWidget::customContextMenuRequested, this, &ArmDisassemblyWidget::showContextMenu);
}

void ArmDisassemblyWidget::clear() {
    m_instructions.clear();
    m_nextAddress.reset();
    renderInstructions(false);
}

void ArmDisassemblyWidget::setInstructions(quint32 base, const QByteArray &bytes, quint32 pc) {
    m_instructions.clear();
    m_nextAddress.reset();
    m_pc = pc & ~quint32(1);
    if (bytes.isEmpty()) {
        renderInstructions(false);
        return;
    }

    const ThumbDecoder decoder;
    if (!decoder.isAvailable() || (base & 1)) {
        renderInstructions(false);
        setPlainText(base & 1 ? tr("Thumb instructions start on halfword boundaries.")
                             : tr("The Thumb disassembler is unavailable."));
        return;
    }

    const auto *code = reinterpret_cast<const uint8_t *>(bytes.constData());
    constexpr quint64 addressLimit = (std::numeric_limits<quint32>::max)();
    const quint64 addressSpaceRemaining = addressLimit - base + 1;
    const size_t size = std::min(addressSpaceRemaining, quint64(bytes.size()));
    size_t nextOffset = 0;
    for (size_t offset = 0; offset < size;) {
        // The high five bits of the first halfword specify a 32-bit Thumb encoding.
        // Consume its full width even when Capstone cannot decode the instruction.
        const size_t available = size - offset;
        const bool wide = available >= 2 && code[offset + 1] >= 0xE8;
        const size_t width = wide ? 4 : 2;
        const size_t length = std::min(width, available);
        const quint32 address = base + static_cast<quint32>(offset);
        Instruction row{address, bytes.sliced(offset, length), {}, {}, std::nullopt};
        const cs_insn *instruction = length == width ? decoder.decode(code + offset, width, address) : nullptr;
        if (instruction) {
            row.mnemonic = QString::fromLatin1(instruction->mnemonic);
            row.operands = QString::fromLatin1(instruction->op_str);
            row.branchTarget = decoder.branchTarget(*instruction);
            row.controlFlow = row.branchTarget.has_value() || decoder.isControlFlow(*instruction);
        } else {
            const bool fullHalfwords = !(length & 1);
            row.mnemonic = fullHalfwords ? QStringLiteral(".hword") : QStringLiteral(".byte");
            QStringList values;
            for (size_t index = 0; index < length; index += fullHalfwords ? 2 : 1) {
                const uint value = fullHalfwords ? qFromLittleEndian<quint16>(code + offset + index)
                                                 : code[offset + index];
                values.append(QStringLiteral("0x%1").arg(value, fullHalfwords ? 4 : 2, 16, QLatin1Char('0')));
            }
            row.operands = values.join(QStringLiteral(", "));
        }
        m_instructions.append(std::move(row));
        // Let the next window retry a partial row with a complete instruction.
        nextOffset = offset + (length == width ? length : 0);
        offset += length;
    }
    const quint64 next = quint64(base) + nextOffset;
    if (nextOffset && next <= addressLimit) {
        m_nextAddress = static_cast<quint32>(next);
    }
    renderInstructions(false);
}

void ArmDisassemblyWidget::setProgramCounter(quint32 pc) {
    pc &= ~quint32(1);
    if (m_pc != pc) {
        m_pc = pc;
        if (!m_instructions.isEmpty()) renderInstructions(true);
    }
}

void ArmDisassemblyWidget::setBreakpoints(const QSet<quint32> &breakpoints) {
    if (m_breakpoints != breakpoints) {
        m_breakpoints = breakpoints;
        if (!m_instructions.isEmpty()) renderInstructions(true);
    }
}

void ArmDisassemblyWidget::renderInstructions(bool preservePosition) {
    const int position = preservePosition ? textCursor().position() : 0;
    const int anchor = preservePosition ? textCursor().anchor() : 0;
    const int scroll = preservePosition ? verticalScrollBar()->value() : 0;
    const int horizontalScroll = preservePosition ? horizontalScrollBar()->value() : 0;

    int pcRow = -1;
    QStringList lines;
    lines.reserve(m_instructions.size());
    for (const Instruction &row : m_instructions) {
        const bool atPc = row.address == m_pc;
        if (atPc) pcRow = static_cast<int>(lines.size());
        lines.append(QStringLiteral("%1 %2%3  %4  %5 %6")
                     .arg(displayAddress(row.address),
                          atPc ? QStringLiteral(">") : QStringLiteral(" "),
                          m_breakpoints.contains(row.address) ? QStringLiteral("X") : QStringLiteral(" "),
                          QString::fromLatin1(row.bytes.toHex(' ')).leftJustified(11),
                          row.mnemonic, row.operands));
    }

    cursorState(false);
    clearAllHighlights();
    setPlainText(lines.join(QLatin1Char('\n')));
    auto block = document()->begin();
    for (const Instruction &row : m_instructions) {
        block.setUserData(row.controlFlow ? new AsmHighlighter::ThumbControlFlow(row.branchTarget.has_value())
                                          : nullptr);
        block = block.next();
    }
    rehighlightSyntax();
    if (pcRow >= 0) {
        setTextCursor(QTextCursor(document()->findBlockByNumber(pcRow)));
        addHighlight(QColor(Qt::blue).lighter(180), QColor(Qt::blue).darker(160));
    }

    const int last = document()->characterCount() - 1;
    QTextCursor cursor(document());
    cursor.setPosition(std::min(last, anchor));
    cursor.setPosition(std::min(last, position), QTextCursor::KeepAnchor);
    setTextCursor(cursor);
    cursorState(!m_instructions.isEmpty());
    updateAllHighlights();
    verticalScrollBar()->setValue(scroll);
    horizontalScrollBar()->setValue(horizontalScroll);
}

void ArmDisassemblyWidget::showContextMenu(const QPoint &position) {
    const int index = cursorForPosition(position).blockNumber();
    std::unique_ptr<QMenu> menu(createStandardContextMenu(position));
    if (index >= 0 && index < m_instructions.size()) {
        const Instruction &row = m_instructions.at(index);
        menu->addSeparator();
        menu->addAction(tr("Toggle Breakpoint"), this, [this, address = row.address] {
            emit breakpointToggled(address);
        });
        if (row.branchTarget) {
            const quint32 target = *row.branchTarget;
            menu->addAction(tr("Go to Branch Target (%1)").arg(displayAddress(target)), this, [this, target] {
                emit gotoAddressRequested(target);
            });
        }
        menu->addAction(tr("Show in Memory"), this, [this, address = row.address] {
            emit showMemoryRequested(address);
        });
    }
    menu->exec(viewport()->mapToGlobal(position));
}

void ArmDisassemblyWidget::changeEvent(QEvent *event) {
    DataWidget::changeEvent(event);
    if (event->type() == QEvent::PaletteChange) updateDarkMode();
}
