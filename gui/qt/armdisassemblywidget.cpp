#include "armdisassemblywidget.h"

#include <QtCore/QEvent>
#include <QtCore/QtEndian>
#include <QtGui/QFontDatabase>
#include <QtGui/QKeyEvent>
#include <QtGui/QTextBlock>
#include <QtGui/QWheelEvent>
#include <QtWidgets/QMenu>
#include <QtWidgets/QScrollBar>

#include <capstone.h>

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <memory>

namespace {

constexpr quint64 AddressLimit = (std::numeric_limits<quint32>::max)();
constexpr qsizetype MaxInstructions = 512;

qsizetype instructionWidth(QByteArrayView bytes, qsizetype offset) {
    // The high five bits of the first halfword identify 32-bit Thumb encodings.
    return bytes.size() - offset >= 2 && static_cast<quint8>(bytes[offset + 1]) >= 0xE8 ? 4 : 2;
}

bool endsAtInstructionBoundary(QByteArrayView bytes) {
    qsizetype offset = 0;
    while (offset < bytes.size()) offset += instructionWidth(bytes, offset);
    return offset == bytes.size();
}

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
    connect(verticalScrollBar(), &QScrollBar::actionTriggered, this, [this](int action) {
        if (action == QAbstractSlider::SliderSingleStepSub || action == QAbstractSlider::SliderPageStepSub) {
            requestAtScrollEdge(DisassemblyDirection::Previous);
        } else if (action == QAbstractSlider::SliderSingleStepAdd || action == QAbstractSlider::SliderPageStepAdd) {
            requestAtScrollEdge(DisassemblyDirection::Next);
        }
    });
}

void ArmDisassemblyWidget::clear() {
    m_instructions.clear();
    m_nextAddress.reset();
    setScrollAvailability(false, false);
    renderInstructions(false);
}

void ArmDisassemblyWidget::setInstructions(quint32 base, const QByteArray &bytes, quint32 pc) {
    m_pc = pc & ~quint32(1);
    if (base & 1) {
        clear();
        setPlainText(tr("Thumb instructions start on halfword boundaries."));
        return;
    }

    m_instructions = decodeInstructions(base, bytes);
    if (m_instructions.isEmpty()) {
        clear();
        if (!bytes.isEmpty()) setPlainText(tr("The Thumb disassembler is unavailable."));
        return;
    }

    updateNextAddress(base);
    renderInstructions(false);
}

void ArmDisassemblyWidget::prependInstructions(quint32 base, const QByteArray &bytes) {
    if (m_instructions.isEmpty() || (base & 1) || bytes.size() < 2 ||
        quint64(base) + bytes.size() != m_instructions.first().address) return;

    // A read can start on the second halfword of a 32-bit instruction. Try
    // both starting boundaries and favor a decode that meets the loaded rows.
    // For arbitrary data, fall back to displaying any trailing halfword as data.
    QByteArrayView code(bytes);
    if (code.size() > 2 && !endsAtInstructionBoundary(code) && endsAtInstructionBoundary(code.sliced(2))) {
        base += 2;
        code = code.sliced(2);
    }
    QVector<Instruction> rows = decodeInstructions(base, code);
    const qsizetype added = rows.size();
    if (!added || added >= MaxInstructions) return;

    const qsizetype retained = MaxInstructions - added;
    if (m_instructions.size() > retained) {
        m_nextAddress = m_instructions.at(retained).address;
        m_instructions.resize(retained);
    }
    rows.append(std::move(m_instructions));
    m_instructions = std::move(rows);
    renderInstructions(true, static_cast<int>(added), -1);
}

void ArmDisassemblyWidget::appendInstructions(quint32 base, const QByteArray &bytes) {
    if (m_instructions.isEmpty() || m_nextAddress != base) return;
    QVector<Instruction> rows = decodeInstructions(base, bytes);
    if (rows.isEmpty() || rows.size() >= MaxInstructions) return;

    // The following read starts at the incomplete instruction when one straddles the boundary.
    if (m_instructions.last().address == base) m_instructions.removeLast();
    const qsizetype evicted = std::max(qsizetype(0), m_instructions.size() + rows.size() - MaxInstructions);
    m_instructions.remove(0, evicted);
    m_instructions.append(std::move(rows));
    updateNextAddress(base);
    renderInstructions(true, -static_cast<int>(evicted), 1);
}

void ArmDisassemblyWidget::updateNextAddress(quint32 base) {
    m_nextAddress.reset();
    const Instruction &last = m_instructions.last();
    // Let the following read retry a partial row with a complete instruction.
    const quint64 next = quint64(last.address) +
        (last.bytes.size() == instructionWidth(last.bytes, 0) ? last.bytes.size() : 0);
    if (next > base && next <= AddressLimit) m_nextAddress = static_cast<quint32>(next);
}

std::optional<quint32> ArmDisassemblyWidget::firstAddress() const {
    if (m_instructions.isEmpty()) return std::nullopt;
    return m_instructions.first().address;
}

QVector<ArmDisassemblyWidget::Instruction> ArmDisassemblyWidget::decodeInstructions(quint32 base, QByteArrayView bytes) {
    if (bytes.isEmpty()) return {};
    const ThumbDecoder decoder;
    if (!decoder.isAvailable()) return {};

    QVector<Instruction> rows;
    const auto *code = reinterpret_cast<const uint8_t *>(bytes.constData());
    const qsizetype size = static_cast<qsizetype>(std::min(AddressLimit - base + 1, quint64(bytes.size())));
    bytes = bytes.first(size);
    for (qsizetype offset = 0; offset < size;) {
        const qsizetype width = instructionWidth(bytes, offset);
        const qsizetype length = std::min(width, size - offset);
        const quint32 address = base + static_cast<quint32>(offset);
        Instruction row{address, bytes.sliced(offset, length).toByteArray(), {}, {}, std::nullopt};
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
            for (qsizetype index = 0; index < length; index += fullHalfwords ? 2 : 1) {
                const uint value = fullHalfwords ? qFromLittleEndian<quint16>(code + offset + index)
                                                 : code[offset + index];
                values.append(QStringLiteral("0x%1").arg(value, fullHalfwords ? 4 : 2, 16, QLatin1Char('0')));
            }
            row.operands = values.join(QStringLiteral(", "));
        }
        rows.append(std::move(row));
        offset += length;
    }
    return rows;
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

void ArmDisassemblyWidget::setScrollAvailability(bool previous, bool next) {
    m_previousAvailable = previous;
    m_nextAvailable = next;
}

void ArmDisassemblyWidget::renderInstructions(bool preservePosition, int rowShift, int scrollStep) {
    const int position = preservePosition ? textCursor().position() : 0;
    const int anchor = preservePosition ? textCursor().anchor() : 0;
    const int scroll = preservePosition ? verticalScrollBar()->value() : 0;
    const int horizontalScroll = preservePosition ? horizontalScrollBar()->value() : 0;
    const int removed = rowShift < 0 ? document()->findBlockByNumber(-rowShift).position() : 0;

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
    const int inserted = rowShift > 0 ? document()->findBlockByNumber(rowShift).position() : 0;
    const int offset = inserted - removed;
    QTextCursor cursor(document());
    cursor.setPosition(std::clamp(anchor + offset, 0, last));
    cursor.setPosition(std::clamp(position + offset, 0, last), QTextCursor::KeepAnchor);
    setTextCursor(cursor);
    cursorState(!m_instructions.isEmpty());
    updateAllHighlights();
    // Reveal one more instruction while keeping the rest of the view in place.
    verticalScrollBar()->setValue(scroll + rowShift + scrollStep);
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

bool ArmDisassemblyWidget::requestAtScrollEdge(DisassemblyDirection direction) {
    const QScrollBar *scroll = verticalScrollBar();
    const bool previous = direction == DisassemblyDirection::Previous;
    const bool available = previous ? m_previousAvailable : m_nextAvailable;
    const int edge = previous ? scroll->minimum() : scroll->maximum();
    if (!available || scroll->value() != edge) return false;
    emit moreInstructionsRequested(direction);
    return true;
}

void ArmDisassemblyWidget::wheelEvent(QWheelEvent *event) {
    const QPoint delta = event->pixelDelta().isNull() ? event->angleDelta() : event->pixelDelta();
    const auto direction = delta.y() > 0 ? DisassemblyDirection::Previous : DisassemblyDirection::Next;
    if (std::abs(delta.y()) > std::abs(delta.x()) && !(event->modifiers() & Qt::ShiftModifier) &&
        requestAtScrollEdge(direction)) {
        event->accept();
        return;
    }
    DataWidget::wheelEvent(event);
}

void ArmDisassemblyWidget::keyPressEvent(QKeyEvent *event) {
    if (event->modifiers() == Qt::NoModifier) {
        const int row = textCursor().blockNumber();
        const bool up = event->key() == Qt::Key_PageUp || (event->key() == Qt::Key_Up && row == 0);
        const bool down = event->key() == Qt::Key_PageDown ||
            (event->key() == Qt::Key_Down && row == document()->blockCount() - 1);
        if ((up || down) && requestAtScrollEdge(up ? DisassemblyDirection::Previous : DisassemblyDirection::Next)) {
            event->accept();
            return;
        }
    }
    DataWidget::keyPressEvent(event);
}
