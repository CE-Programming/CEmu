#ifndef ARMDEBUGGER_H
#define ARMDEBUGGER_H

#include "armgdbclient.h"

#include <QtCore/QHash>
#include <QtCore/QQueue>
#include <QtCore/QSet>
#include <QtCore/QStack>
#include <QtCore/QTimer>
#include <QtWidgets/QDialog>

#include <optional>

class ArmDisassemblyWidget;
class HexWidget;
class QCheckBox;
class QCloseEvent;
class QLabel;
class QLineEdit;
class QPushButton;
class QTabWidget;
class QTableWidget;
class QTreeWidget;
class QTreeWidgetItem;
enum class DisassemblyDirection;

class ArmDebugger : public QDialog {
    Q_OBJECT

public:
    struct PeripheralRegister {
        const char *peripheral;
        const char *name;
        quint32 address;
        quint8 width;
        bool writable;
        bool automatic;
        const char *description;
    };

    explicit ArmDebugger(QWidget *parent = nullptr);
    void connectToServer(quint16 port);
    [[nodiscard]] bool isConnectedToServer(quint16 port) const;

signals:
    void configureServerRequested();
    void reconnectRequested();

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    enum PeripheralRole {
        AddressRole = Qt::UserRole,
        WidthRole,
        WritableRole,
        AutomaticRole,
    };

    void buildUi();
    void populatePeripherals();
    void clearRegisterValues();
    void setTargetRunning(bool running);
    void refreshRegisters();
    void updateCycleCount();
    void refreshPeripherals();
    void refreshNextPeripheral();
    void readPeripheral(QTreeWidgetItem *item, std::function<void()> completed = {});
    void updatePeripheralFilter(const QString &filter);
    void writePeripheral(QTreeWidgetItem *item);
    void gotoMemoryAddress(quint32 address);
    void refreshMemoryView();
    void updateMemoryControls();
    bool hasMemoryEdits() const;
    void writeMemoryEdits(const QByteArray &edits, qsizetype start = 0);
    void verifyMemoryEdits(const QByteArray &edits, bool writesSucceeded);
    bool promptAddress(quint32 initial, quint32 &address);
    void gotoDisassemblyAddress(std::optional<quint32> address);
    void refreshDisassembly();
    void loadMoreInstructions(DisassemblyDirection direction);
    void updateDisassemblyControls();
    void addBreakpoint();
    void removeBreakpoint();
    void changeBreakpoint(quint32 address, bool insert);
    static bool parseValue(const QString &text, quint32 &value);
    static QString formatValue(quint32 value, unsigned int width);
    static quint32 littleEndianValue(const QByteArray &data);
    static QByteArray littleEndianBytes(quint32 value, unsigned int width);

    ArmGdbClient m_client;
    QTimer m_refreshTimer;
    QLabel *m_status = nullptr;
    QPushButton *m_connect = nullptr;
    QPushButton *m_halt = nullptr;
    QPushButton *m_continue = nullptr;
    QPushButton *m_step = nullptr;
    QPushButton *m_reset = nullptr;
    QPushButton *m_refresh = nullptr;
    QTableWidget *m_registers = nullptr;
    QLabel *m_cycleCount = nullptr;
    QPushButton *m_zeroCycles = nullptr;
    std::optional<quint64> m_cycles;
    quint64 m_cycleBaseline = 0;
    QTableWidget *m_breakpoints = nullptr;
    QTreeWidget *m_peripherals = nullptr;
    QLineEdit *m_filter = nullptr;
    QCheckBox *m_autoRefresh = nullptr;
    QTabWidget *m_tabs = nullptr;
    QWidget *m_cpuTab = nullptr;
    QWidget *m_memoryTab = nullptr;
    QWidget *m_peripheralTab = nullptr;
    HexWidget *m_memory = nullptr;
    QLabel *m_memoryStatus = nullptr;
    QPushButton *m_memoryGoto = nullptr;
    QPushButton *m_memoryPrevious = nullptr;
    QPushButton *m_memoryNext = nullptr;
    QPushButton *m_memoryApply = nullptr;
    QPushButton *m_memoryDiscard = nullptr;
    ArmDisassemblyWidget *m_disassembly = nullptr;
    QPushButton *m_disassemblyBack = nullptr;
    QPushButton *m_disassemblyNext = nullptr;
    QPushButton *m_disassemblyGoto = nullptr;
    QPushButton *m_disassemblyPc = nullptr;
    QLabel *m_disassemblyStatus = nullptr;
    QSet<quint32> m_breakpointAddresses;
    QSet<quint32> m_pendingBreakpoints;
    std::optional<quint32> m_programCounter;
    std::optional<quint32> m_disassemblyAddress;
    QStack<std::optional<quint32>> m_disassemblyHistory;
    quint64 m_disassemblyGeneration = 0;
    bool m_disassemblyReadPending = false;
    QQueue<QTreeWidgetItem *> m_peripheralReads;
    bool m_peripheralRefreshInFlight = false;
    QByteArray m_memoryOriginal;
    quint32 m_memoryAddress = 0x20000000;
    quint64 m_memoryGeneration = 0;
    bool m_memoryReadPending = false;
    bool m_memoryValid = false;
    bool m_memoryMoveCursor = true;
    bool m_memoryApplying = false;
    quint16 m_serverPort = 0;
    bool m_updating = false;
};

#endif
