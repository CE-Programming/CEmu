#ifndef ARMDISASSEMBLYWIDGET_H
#define ARMDISASSEMBLYWIDGET_H

#include "datawidget.h"

#include <QtCore/QByteArray>
#include <QtCore/QSet>
#include <QtCore/QVector>

#include <optional>

class ArmDisassemblyWidget : public DataWidget {
    Q_OBJECT

public:
    explicit ArmDisassemblyWidget(QWidget *parent = nullptr);

    void clear();
    void setInstructions(quint32 base, const QByteArray &bytes, quint32 pc);
    void setProgramCounter(quint32 pc);
    void setBreakpoints(const QSet<quint32> &breakpoints);
    [[nodiscard]] std::optional<quint32> nextAddress() const { return m_nextAddress; }

signals:
    void breakpointToggled(quint32 address);
    void gotoAddressRequested(quint32 address);
    void showMemoryRequested(quint32 address);

protected:
    void changeEvent(QEvent *event) override;

private:
    struct Instruction {
        quint32 address;
        QByteArray bytes;
        QString mnemonic;
        QString operands;
        std::optional<quint32> branchTarget;
        bool controlFlow = false;
    };

    void renderInstructions(bool preservePosition);
    void showContextMenu(const QPoint &position);

    QVector<Instruction> m_instructions;
    QSet<quint32> m_breakpoints;
    std::optional<quint32> m_nextAddress;
    quint32 m_pc = 0;
};

#endif
