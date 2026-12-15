#ifndef ARMDISASSEMBLYWIDGET_H
#define ARMDISASSEMBLYWIDGET_H

#include "datawidget.h"

#include <QtCore/QByteArray>
#include <QtCore/QByteArrayView>
#include <QtCore/QSet>
#include <QtCore/QVector>

#include <optional>

enum class DisassemblyDirection { Previous, Next };

class ArmDisassemblyWidget : public DataWidget {
    Q_OBJECT

public:
    explicit ArmDisassemblyWidget(QWidget *parent = nullptr);

    void clear();
    void setInstructions(quint32 base, const QByteArray &bytes, quint32 pc);
    void prependInstructions(quint32 base, const QByteArray &bytes);
    void appendInstructions(quint32 base, const QByteArray &bytes);
    void setProgramCounter(quint32 pc);
    void setBreakpoints(const QSet<quint32> &breakpoints);
    void setScrollAvailability(bool previous, bool next);
    [[nodiscard]] std::optional<quint32> firstAddress() const;
    [[nodiscard]] std::optional<quint32> nextAddress() const { return m_nextAddress; }

signals:
    void breakpointToggled(quint32 address);
    void gotoAddressRequested(quint32 address);
    void showMemoryRequested(quint32 address);
    void moreInstructionsRequested(DisassemblyDirection direction);

protected:
    void changeEvent(QEvent *event) override;
    void wheelEvent(QWheelEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

private:
    struct Instruction {
        quint32 address;
        QByteArray bytes;
        QString mnemonic;
        QString operands;
        std::optional<quint32> branchTarget;
        bool controlFlow = false;
    };

    static QVector<Instruction> decodeInstructions(quint32 base, QByteArrayView bytes);
    void updateNextAddress(quint32 base);
    bool requestAtScrollEdge(DisassemblyDirection direction);
    void renderInstructions(bool preservePosition, int rowShift = 0, int scrollStep = 0);
    void showContextMenu(const QPoint &position);

    QVector<Instruction> m_instructions;
    QSet<quint32> m_breakpoints;
    std::optional<quint32> m_nextAddress;
    bool m_previousAvailable = false;
    bool m_nextAvailable = false;
    quint32 m_pc = 0;
};

#endif
