#include "armdebugger.h"
#include "armdisassemblywidget.h"
#include "debugger/hexwidget.h"

#include <QtGui/QCloseEvent>
#include <QtGui/QFontDatabase>
#include <QtGui/QIcon>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QGroupBox>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QSplitter>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QTreeWidget>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <array>
#include <limits>

namespace {

using Register = ArmDebugger::PeripheralRegister;

struct MemoryRegion {
    quint32 begin;
    quint32 end;
    bool writable;
};

constexpr quint32 MemoryPageSize = 512;
constexpr quint32 DisassemblyWindowSize = 128;
constexpr qsizetype ProgramCounterRegister = 15;
constexpr std::array<MemoryRegion, 2> MemoryRegions = {{
    {0x00000000, 0x00040000, false}, // SAMD21E18A flash
    {0x20000000, 0x20008000, true},  // SAMD21E18A SRAM
}};

const MemoryRegion *memoryRegion(quint32 address) {
    for (const MemoryRegion &region : MemoryRegions) {
        if (address >= region.begin && address < region.end) return &region;
    }
    return nullptr;
}

quint32 memoryPageBase(quint32 address) {
    return address & ~(memoryRegion(address) ? MemoryPageSize - 1 : 3u);
}

constexpr std::array<Register, 111> PeripheralRegisters = {{
    {"PM", "SLEEP",       0x40000401, 1, true,  true,  "Sleep mode"},
    {"PM", "CPUSEL",      0x40000408, 1, true,  true,  "CPU clock prescaler"},
    {"PM", "APBASEL",     0x40000409, 1, true,  true,  "APBA clock prescaler"},
    {"PM", "APBBSEL",     0x4000040A, 1, true,  true,  "APBB clock prescaler"},
    {"PM", "APBCSEL",     0x4000040B, 1, true,  true,  "APBC clock prescaler"},
    {"PM", "AHBMASK",     0x40000414, 4, true,  true,  "AHB clock mask"},
    {"PM", "APBAMASK",    0x40000418, 4, true,  true,  "APBA clock mask"},
    {"PM", "APBBMASK",    0x4000041C, 4, true,  true,  "APBB clock mask"},
    {"PM", "APBCMASK",    0x40000420, 4, true,  true,  "APBC clock mask"},
    {"PM", "INTENCLR",    0x40000434, 1, true,  true,  "Interrupt enable clear"},
    {"PM", "INTENSET",    0x40000435, 1, true,  true,  "Interrupt enable set"},
    {"PM", "INTFLAG",     0x40000436, 1, true,  true,  "Interrupt flags (write one to clear)"},
    {"PM", "RCAUSE",      0x40000438, 1, false, true,  "Reset cause"},

    {"SYSCTRL", "PCLKSR",    0x4000080C, 4, false, true, "Power and clock status (modeled ready state)"},
    {"SYSCTRL", "XOSC",      0x40000810, 2, false, true, "External oscillator (reset-value stub)"},
    {"SYSCTRL", "XOSC32K",   0x40000814, 2, false, true, "32 kHz external oscillator (reset-value stub)"},
    {"SYSCTRL", "OSC32K",    0x40000818, 4, false, true, "32 kHz oscillator (reset-value stub)"},
    {"SYSCTRL", "OSCULP32K", 0x4000081C, 1, false, true, "Ultra-low-power oscillator (reset-value stub)"},
    {"SYSCTRL", "OSC8M",     0x40000820, 4, false, true, "8 MHz oscillator (reset-value stub)"},
    {"SYSCTRL", "DFLLCTRL",  0x40000824, 2, false, true, "DFLL control (reset-value stub)"},
    {"SYSCTRL", "DFLLVAL",   0x40000828, 4, false, true, "DFLL value (reset-value stub)"},
    {"SYSCTRL", "DFLLMUL",   0x4000082C, 4, false, true, "DFLL multiplier (reset-value stub)"},
    {"SYSCTRL", "BOD33",     0x40000834, 4, false, true, "Brown-out detector (reset-value stub)"},
    {"SYSCTRL", "VREG",      0x4000083C, 2, false, true, "Voltage regulator (reset-value stub)"},
    {"SYSCTRL", "DPLLCTRLA", 0x40000844, 1, false, true, "DPLL control A (reset-value stub)"},
    {"SYSCTRL", "DPLLRATIO", 0x40000848, 4, false, true, "DPLL ratio (reset-value stub)"},
    {"SYSCTRL", "DPLLCTRLB", 0x4000084C, 4, false, true, "DPLL control B (reset-value stub)"},
    {"SYSCTRL", "DPLLSTATUS",0x40000850, 1, false, true, "DPLL status (reset-value stub)"},

    {"GCLK", "CTRL",    0x40000C00, 1, true,  true, "Generic clock control"},
    {"GCLK", "STATUS",  0x40000C01, 1, false, true, "Synchronization status"},
    {"GCLK", "CLKCTRL", 0x40000C02, 2, true,  true, "Selected generic clock channel"},
    {"GCLK", "GENCTRL", 0x40000C04, 4, true,  true, "Selected generator control"},
    {"GCLK", "GENDIV",  0x40000C08, 4, true,  true, "Selected generator divider"},

    {"NVMCTRL", "CTRLA",    0x41004000, 2, true,  true, "NVM command and key"},
    {"NVMCTRL", "CTRLB",    0x41004004, 4, true,  true, "NVM configuration"},
    {"NVMCTRL", "PARAM",    0x41004008, 4, false, true, "NVM parameters"},
    {"NVMCTRL", "INTENCLR", 0x4100400C, 1, true,  true, "Interrupt enable clear"},
    {"NVMCTRL", "INTENSET", 0x41004010, 1, true,  true, "Interrupt enable set"},
    {"NVMCTRL", "INTFLAG",  0x41004014, 1, true,  true, "Interrupt flags"},
    {"NVMCTRL", "STATUS",   0x41004018, 2, true,  true, "NVM status"},
    {"NVMCTRL", "ADDR",     0x4100401C, 4, true,  true, "NVM address"},
    {"NVMCTRL", "LOCK",     0x41004020, 2, true,  true, "Region locks"},

    {"SERCOM0", "CTRLA",    0x42000800, 4, true,  true,  "SPI/USART control A"},
    {"SERCOM0", "CTRLB",    0x42000804, 4, true,  true,  "SPI/USART control B"},
    {"SERCOM0", "BAUD",     0x4200080C, 2, true,  true,  "Baud rate"},
    {"SERCOM0", "RXPL",     0x4200080E, 1, true,  true,  "USART receive pulse length"},
    {"SERCOM0", "INTENCLR", 0x42000814, 1, true,  true,  "Interrupt enable clear"},
    {"SERCOM0", "INTENSET", 0x42000816, 1, true,  true,  "Interrupt enable set"},
    {"SERCOM0", "INTFLAG",  0x42000818, 1, true,  true,  "Interrupt flags"},
    {"SERCOM0", "STATUS",   0x4200081A, 2, true,  true,  "SPI/USART status"},
    {"SERCOM0", "SYNCBUSY", 0x4200081C, 4, false, true,  "Synchronization status"},
    {"SERCOM0", "ADDR",     0x42000824, 4, true,  true,  "SPI address"},
    {"SERCOM0", "DATA",     0x42000828, 2, true,  false, "FIFO data (non-consuming peek)"},

    {"SERCOM1", "CTRLA",    0x42000C00, 4, true,  true,  "SPI/USART control A"},
    {"SERCOM1", "CTRLB",    0x42000C04, 4, true,  true,  "SPI/USART control B"},
    {"SERCOM1", "BAUD",     0x42000C0C, 2, true,  true,  "Baud rate"},
    {"SERCOM1", "RXPL",     0x42000C0E, 1, true,  true,  "USART receive pulse length"},
    {"SERCOM1", "INTENCLR", 0x42000C14, 1, true,  true,  "Interrupt enable clear"},
    {"SERCOM1", "INTENSET", 0x42000C16, 1, true,  true,  "Interrupt enable set"},
    {"SERCOM1", "INTFLAG",  0x42000C18, 1, true,  true,  "Interrupt flags"},
    {"SERCOM1", "STATUS",   0x42000C1A, 2, true,  true,  "SPI/USART status"},
    {"SERCOM1", "SYNCBUSY", 0x42000C1C, 4, false, true,  "Synchronization status"},
    {"SERCOM1", "ADDR",     0x42000C24, 4, true,  true,  "SPI address"},
    {"SERCOM1", "DATA",     0x42000C28, 2, true,  false, "FIFO data (non-consuming peek)"},

    {"SERCOM2", "CTRLA",    0x42001000, 4, true,  true,  "SPI/USART control A"},
    {"SERCOM2", "CTRLB",    0x42001004, 4, true,  true,  "SPI/USART control B"},
    {"SERCOM2", "BAUD",     0x4200100C, 2, true,  true,  "Baud rate"},
    {"SERCOM2", "RXPL",     0x4200100E, 1, true,  true,  "USART receive pulse length"},
    {"SERCOM2", "INTENCLR", 0x42001014, 1, true,  true,  "Interrupt enable clear"},
    {"SERCOM2", "INTENSET", 0x42001016, 1, true,  true,  "Interrupt enable set"},
    {"SERCOM2", "INTFLAG",  0x42001018, 1, true,  true,  "Interrupt flags"},
    {"SERCOM2", "STATUS",   0x4200101A, 2, true,  true,  "SPI/USART status"},
    {"SERCOM2", "SYNCBUSY", 0x4200101C, 4, false, true,  "Synchronization status"},
    {"SERCOM2", "ADDR",     0x42001024, 4, true,  true,  "SPI address"},
    {"SERCOM2", "DATA",     0x42001028, 2, true,  false, "FIFO data (non-consuming peek)"},

    {"SERCOM3", "CTRLA",    0x42001400, 4, true,  true,  "SPI/USART control A"},
    {"SERCOM3", "CTRLB",    0x42001404, 4, true,  true,  "SPI/USART control B"},
    {"SERCOM3", "BAUD",     0x4200140C, 2, true,  true,  "Baud rate"},
    {"SERCOM3", "RXPL",     0x4200140E, 1, true,  true,  "USART receive pulse length"},
    {"SERCOM3", "INTENCLR", 0x42001414, 1, true,  true,  "Interrupt enable clear"},
    {"SERCOM3", "INTENSET", 0x42001416, 1, true,  true,  "Interrupt enable set"},
    {"SERCOM3", "INTFLAG",  0x42001418, 1, true,  true,  "Interrupt flags"},
    {"SERCOM3", "STATUS",   0x4200141A, 2, true,  true,  "SPI/USART status"},
    {"SERCOM3", "SYNCBUSY", 0x4200141C, 4, false, true,  "Synchronization status"},
    {"SERCOM3", "ADDR",     0x42001424, 4, true,  true,  "SPI address"},
    {"SERCOM3", "DATA",     0x42001428, 2, true,  false, "FIFO data (non-consuming peek)"},

    {"SysTick", "CTRL",  0xE000E010, 4, true,  true, "SysTick control and status"},
    {"SysTick", "LOAD",  0xE000E014, 4, true,  true, "Reload value"},
    {"SysTick", "VAL",   0xE000E018, 4, true,  true, "Current value; writing clears it"},
    {"SysTick", "CALIB", 0xE000E01C, 4, false, true, "Calibration value"},

    {"NVIC", "ISER", 0xE000E100, 4, true,  true, "Interrupt set-enable"},
    {"NVIC", "ICER", 0xE000E180, 4, true,  true, "Interrupt clear-enable"},
    {"NVIC", "ISPR", 0xE000E200, 4, true,  true, "Interrupt set-pending"},
    {"NVIC", "ICPR", 0xE000E280, 4, true,  true, "Interrupt clear-pending"},
    {"NVIC", "IPR0", 0xE000E400, 4, true,  true, "Interrupt priorities 0-3"},
    {"NVIC", "IPR1", 0xE000E404, 4, true,  true, "Interrupt priorities 4-7"},
    {"NVIC", "IPR2", 0xE000E408, 4, true,  true, "Interrupt priorities 8-11"},
    {"NVIC", "IPR3", 0xE000E40C, 4, true,  true, "Interrupt priorities 12-15"},
    {"NVIC", "IPR4", 0xE000E410, 4, true,  true, "Interrupt priorities 16-19"},
    {"NVIC", "IPR5", 0xE000E414, 4, true,  true, "Interrupt priorities 20-23"},
    {"NVIC", "IPR6", 0xE000E418, 4, true,  true, "Interrupt priorities 24-27"},
    {"NVIC", "IPR7", 0xE000E41C, 4, true,  true, "Interrupt priorities 28-31"},

    {"SCB", "CPUID", 0xE000ED00, 4, false, true, "Cortex-M0+ identification"},
    {"SCB", "ICSR",  0xE000ED04, 4, true,  true, "Interrupt control and state"},
    {"SCB", "VTOR",  0xE000ED08, 4, true,  true, "Vector table offset"},
    {"SCB", "AIRCR", 0xE000ED0C, 4, true,  true, "Application interrupt/reset control"},
    {"SCB", "SCR",   0xE000ED10, 4, true,  true, "System control"},
    {"SCB", "CCR",   0xE000ED14, 4, false, true, "Configuration and control"},
    {"SCB", "SHPR2", 0xE000ED1C, 4, true,  true, "System handler priority 2"},
    {"SCB", "SHPR3", 0xE000ED20, 4, true,  true, "System handler priority 3"},
    {"SCB", "SHCSR", 0xE000ED24, 4, false, true, "System handler control and state"},
}};

constexpr std::array<const char *, 17> RegisterNames = {{
    "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9",
    "r10", "r11", "r12", "sp", "lr", "pc", "xpsr",
}};

} // namespace

ArmDebugger::ArmDebugger(QWidget *parent) : QDialog(parent) {
    setWindowTitle(tr("ARM Coprocessor Debugger"));
    setWindowFlag(Qt::Window, true);
    resize(980, 700);
    buildUi();
    populatePeripherals();
    clearRegisterValues();
    setTargetRunning(false);

    m_refreshTimer.setInterval(1000);
    connect(&m_refreshTimer, &QTimer::timeout, this, [this] {
        if (m_autoRefresh->isChecked() && m_client.isIdle()) refreshRegisters();
    });
    m_refreshTimer.start();

    connect(&m_client, &ArmGdbClient::ready, this, [this] {
        m_status->setText(tr("Connected on 127.0.0.1:%1. Use Halt to inspect.").arg(m_serverPort));
        setTargetRunning(true);
    });
    connect(&m_client, &ArmGdbClient::disconnected, this, [this] {
        m_status->setText(tr("Disconnected"));
        clearRegisterValues();
        m_cycleBaseline = 0;
        m_memoryApplying = false;
        m_memoryOriginal.clear();
        m_memory->setData({});
        m_memoryMoveCursor = true;
        m_memoryStatus->setText(tr("Reconnect to read memory."));
        m_breakpoints->setRowCount(0);
        m_breakpointAddresses.clear();
        m_pendingBreakpoints.clear();
        m_disassembly->setBreakpoints(m_breakpointAddresses);
        m_disassembly->clear();
        m_disassemblyStatus->setText(tr("Reconnect to disassemble."));
        setTargetRunning(true);
    });
    connect(&m_client, &ArmGdbClient::errorOccurred, this,
            [this](const QString &message) { m_status->setText(message); });
    connect(&m_client, &ArmGdbClient::targetRunning, this, [this] {
        m_status->setText(tr("ARM target running"));
        setTargetRunning(true);
    });
    connect(&m_client, &ArmGdbClient::targetStopped, this, [this](unsigned int signal) {
        m_status->setText(tr("ARM target halted (signal %1)").arg(signal));
        m_programCounter.reset();
        m_disassemblyAddress.reset();
        m_disassemblyHistory.clear();
        ++m_disassemblyGeneration;
        m_disassembly->clear();
        m_disassemblyStatus->setText(tr("Reading the program counter…"));
        setTargetRunning(false);
        refreshMemoryView();
        refreshRegisters();
    });
    connect(&m_client, &ArmGdbClient::cycleCountReceived, this, [this](quint64 cycles) {
        if (m_client.isRunning()) return;
        if (cycles < m_cycleBaseline) m_cycleBaseline = 0;
        m_cycles = cycles;
        updateCycleCount();
    });
    connect(&m_client, &ArmGdbClient::registersReceived, this,
            [this](const QVector<quint32> &registers) {
        if (m_client.isRunning()) return;
        m_updating = true;
        for (qsizetype row = 0; row != registers.size() && row < m_registers->rowCount(); ++row) {
            m_registers->item(row, 1)->setText(formatValue(registers[row], 4));
        }
        m_updating = false;
        const quint32 programCounter = registers[ProgramCounterRegister] & ~1u;
        if (m_programCounter == programCounter) return;
        m_programCounter = programCounter;
        if (m_disassemblyAddress) {
            m_disassembly->setProgramCounter(programCounter);
        } else {
            ++m_disassemblyGeneration;
            refreshDisassembly();
        }
        updateDisassemblyControls();
    });
    connect(&m_client, &ArmGdbClient::registerWritten, this, [this](unsigned int index, bool success) {
        if ((!success || index == ProgramCounterRegister) && m_client.isReady() && !m_client.isRunning()) {
            if (!success) m_status->setText(tr("Could not write ARM register."));
            m_client.requestRegisters();
        }
    });
    connect(&m_client, &ArmGdbClient::breakpointChanged, this,
            [this](quint32 address, bool inserted, bool success) {
        m_pendingBreakpoints.remove(address);
        if (!m_client.isReady()) return;
        if (!success) {
            m_status->setText(tr("Could not update ARM breakpoint at %1").arg(formatValue(address, 4)));
            return;
        }
        if (inserted) {
            if (m_breakpointAddresses.contains(address)) return;
            m_breakpointAddresses.insert(address);
            const int row = m_breakpoints->rowCount();
            m_breakpoints->insertRow(row);
            auto *item = new QTableWidgetItem(formatValue(address, 4));
            item->setData(Qt::UserRole, address);
            m_breakpoints->setItem(row, 0, item);
        } else {
            m_breakpointAddresses.remove(address);
            for (int row = 0; row != m_breakpoints->rowCount(); ++row) {
                if (m_breakpoints->item(row, 0)->data(Qt::UserRole).toUInt() == address) {
                    m_breakpoints->removeRow(row);
                    break;
                }
            }
        }
        m_disassembly->setBreakpoints(m_breakpointAddresses);
    });
}

void ArmDebugger::connectToServer(quint16 port) {
    m_serverPort = port;
    m_status->setText(tr("Connecting to 127.0.0.1:%1...").arg(port));
    m_connect->setEnabled(false);
    m_client.connectToHost(QStringLiteral("127.0.0.1"), port);
}

bool ArmDebugger::isConnectedToServer(quint16 port) const {
    return m_serverPort == port && m_client.isActive();
}

void ArmDebugger::closeEvent(QCloseEvent *event) {
    if (m_memoryApplying) {
        event->ignore();
        return;
    }
    m_peripheralReads.clear();
    m_client.disconnectFromTarget();
    event->accept();
}

void ArmDebugger::buildUi() {
    auto *layout = new QVBoxLayout(this);
    auto *controls = new QHBoxLayout;
    m_connect = new QPushButton(tr("Reconnect"), this);
    m_runControl = new QPushButton(QIcon(QStringLiteral(":/icons/resources/icons/run.png")), tr("Continue"), this);
    m_runControl->setMinimumWidth(m_runControl->sizeHint().width());
    m_step = new QPushButton(QIcon(QStringLiteral(":/icons/resources/icons/stepin.png")), tr("Step"), this);
    m_reset = new QPushButton(QIcon(QStringLiteral(":/icons/resources/icons/reset.png")), tr("Reset"), this);
    m_refresh = new QPushButton(QIcon(QStringLiteral(":/icons/resources/icons/refresh.png")), tr("Refresh registers"), this);
    m_autoRefresh = new QCheckBox(tr("Poll registers every 1 s"), this);
    const QString refreshTip = tr("Read CPU registers and the automatic registers on the Peripherals tab when it is open. The ARM target must be halted.");
    m_refresh->setToolTip(refreshTip);
    m_autoRefresh->setToolTip(refreshTip);
    controls->addWidget(m_connect);
    controls->addWidget(m_runControl);
    controls->addWidget(m_step);
    controls->addWidget(m_reset);
    controls->addWidget(m_refresh);
    controls->addWidget(m_autoRefresh);
    controls->addStretch();
    layout->addLayout(controls);

    m_tabs = new QTabWidget(this);
    m_cpuTab = new QWidget(m_tabs);
    auto *cpuLayout = new QHBoxLayout(m_cpuTab);
    auto *splitter = new QSplitter(Qt::Horizontal, m_cpuTab);
    auto *left = new QWidget(splitter);
    auto *registerLayout = new QVBoxLayout(left);
    registerLayout->setContentsMargins(0, 0, 0, 0);
    m_registers = new QTableWidget(RegisterNames.size(), 2, left);
    registerLayout->addWidget(m_registers);
    m_registers->setHorizontalHeaderLabels({tr("Register"), tr("Value")});
    m_registers->horizontalHeader()->setStretchLastSection(true);
    m_registers->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    auto *registerRows = m_registers->verticalHeader();
    const int registerRowHeight = m_registers->fontMetrics().height() + 6;
    registerRows->setSectionResizeMode(QHeaderView::Fixed);
    registerRows->setMinimumSectionSize(registerRowHeight);
    registerRows->setDefaultSectionSize(registerRowHeight);
    registerRows->hide();
    for (qsizetype row = 0; row != RegisterNames.size(); ++row) {
        auto *name = new QTableWidgetItem(QString::fromLatin1(RegisterNames[row]));
        name->setFlags(name->flags() & ~Qt::ItemIsEditable);
        m_registers->setItem(row, 0, name);
        m_registers->setItem(row, 1, new QTableWidgetItem);
    }
    connect(m_registers, &QTableWidget::itemChanged, this, [this](QTableWidgetItem *item) {
        if (m_updating || item->column() != 1 || m_client.isRunning()) return;
        quint32 value = 0;
        if (!parseValue(item->text(), value)) {
            m_status->setText(tr("Invalid ARM register value"));
            m_client.requestRegisters();
            return;
        }
        m_client.writeRegister(static_cast<unsigned int>(item->row()), value);
    });

    auto *cycleControls = new QHBoxLayout;
    cycleControls->addWidget(new QLabel(tr("Cycles"), left));
    m_cycleCount = new QLabel(left);
    m_cycleCount->setAccessibleName(tr("ARM cycles"));
    m_cycleCount->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_cycleCount->setToolTip(tr("ARM execution cycles, including modeled wait states."));
    cycleControls->addWidget(m_cycleCount, 1);
    m_zeroCycles = new QPushButton(tr("Zero"), left);
    m_zeroCycles->setToolTip(tr("Start measuring ARM cycles from the current stop."));
    cycleControls->addWidget(m_zeroCycles);
    registerLayout->addLayout(cycleControls);
    connect(m_zeroCycles, &QPushButton::clicked, this, [this] {
        if (!m_cycles) return;
        m_cycleBaseline = *m_cycles;
        updateCycleCount();
    });

    auto *right = new QWidget(splitter);
    auto *rightLayout = new QVBoxLayout(right);
    auto *codeControls = new QHBoxLayout;
    m_disassemblyPc = new QPushButton(tr("Go to PC"), right);
    m_disassemblyGoto = new QPushButton(tr("Go to Address"), right);
    m_disassemblyBack = new QPushButton(tr("Back"), right);
    m_disassemblyNext = new QPushButton(tr("Next Instructions"), right);
    codeControls->addWidget(m_disassemblyPc);
    codeControls->addWidget(m_disassemblyGoto);
    codeControls->addWidget(m_disassemblyBack);
    codeControls->addWidget(m_disassemblyNext);
    codeControls->addStretch();
    rightLayout->addLayout(codeControls);
    m_disassembly = new ArmDisassemblyWidget(right);
    m_disassembly->setToolTip(tr("Right-click an instruction to toggle a breakpoint or open it in Memory."));
    rightLayout->addWidget(m_disassembly, 4);
    m_disassemblyStatus = new QLabel(tr("Halt the ARM target to disassemble."), right);
    rightLayout->addWidget(m_disassemblyStatus);
    auto *breakGroup = new QGroupBox(tr("Virtual breakpoints"), right);
    auto *breakLayout = new QVBoxLayout(breakGroup);
    m_breakpoints = new QTableWidget(0, 1, breakGroup);
    m_breakpoints->setHorizontalHeaderLabels({tr("Address")});
    m_breakpoints->horizontalHeader()->setStretchLastSection(true);
    m_breakpoints->verticalHeader()->hide();
    m_breakpoints->setEditTriggers(QAbstractItemView::NoEditTriggers);
    auto *breakButtons = new QHBoxLayout;
    auto *addBreak = new QPushButton(tr("Add"), breakGroup);
    auto *removeBreak = new QPushButton(tr("Remove"), breakGroup);
    breakButtons->addWidget(addBreak);
    breakButtons->addWidget(removeBreak);
    breakLayout->addWidget(m_breakpoints);
    breakLayout->addLayout(breakButtons);
    rightLayout->addWidget(breakGroup, 1);

    splitter->addWidget(left);
    splitter->addWidget(right);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 2);
    cpuLayout->addWidget(splitter);
    m_tabs->addTab(m_cpuTab, tr("CPU and Disassembly"));

    m_memoryTab = new QWidget(m_tabs);
    auto *memoryLayout = new QVBoxLayout(m_memoryTab);
    auto *memoryControls = new QHBoxLayout;
    m_memoryGoto = new QPushButton(tr("Go to Address"), m_memoryTab);
    m_memoryPrevious = new QPushButton(tr("Previous Page"), m_memoryTab);
    m_memoryNext = new QPushButton(tr("Next Page"), m_memoryTab);
    m_memoryApply = new QPushButton(tr("Apply"), m_memoryTab);
    m_memoryDiscard = new QPushButton(tr("Discard"), m_memoryTab);
    memoryControls->addWidget(m_memoryGoto);
    memoryControls->addWidget(m_memoryPrevious);
    memoryControls->addWidget(m_memoryNext);
    memoryControls->addStretch();
    memoryControls->addWidget(m_memoryDiscard);
    memoryControls->addWidget(m_memoryApply);
    memoryLayout->addLayout(memoryControls);
    m_memory = new HexWidget(m_memoryTab);
    m_memory->setExternalAddressSpace();
    m_memory->setBytesPerLine(16);
    memoryLayout->addWidget(m_memory, 1);
    m_memoryStatus = new QLabel(tr("Halt the ARM target to read memory."), m_memoryTab);
    memoryLayout->addWidget(m_memoryStatus);
    m_tabs->addTab(m_memoryTab, tr("Memory"));

    m_peripheralTab = new QWidget(m_tabs);
    auto *peripheralLayout = new QVBoxLayout(m_peripheralTab);
    auto *filterLayout = new QHBoxLayout;
    m_filter = new QLineEdit(m_peripheralTab);
    m_filter->setPlaceholderText(tr("Find peripheral or register..."));
    auto *readSelected = new QPushButton(tr("Read selected"), m_peripheralTab);
    filterLayout->addWidget(m_filter, 1);
    filterLayout->addWidget(readSelected);
    m_peripherals = new QTreeWidget(m_peripheralTab);
    m_peripherals->setColumnCount(6);
    m_peripherals->setHeaderLabels({tr("Register"), tr("Address"), tr("Width"),
                                    tr("Value"), tr("Access"), tr("Description")});
    m_peripherals->setAlternatingRowColors(true);
    m_peripherals->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_peripherals->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    m_peripherals->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    m_peripherals->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    m_peripherals->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    m_peripherals->header()->setSectionResizeMode(4, QHeaderView::ResizeToContents);
    m_peripherals->header()->setStretchLastSection(true);
    peripheralLayout->addLayout(filterLayout);
    peripheralLayout->addWidget(m_peripherals);
    m_tabs->addTab(m_peripheralTab, tr("Peripherals"));
    layout->addWidget(m_tabs);

    connect(m_tabs, &QTabWidget::currentChanged, this, [this] {
        m_peripheralReads.clear();
        if (m_tabs->currentWidget() == m_cpuTab) refreshDisassembly();
        if (m_tabs->currentWidget() == m_peripheralTab) refreshPeripherals();
        if (m_tabs->currentWidget() == m_memoryTab) refreshMemoryView();
    });

    auto *footer = new QGridLayout;
    auto *serverSettings = new QPushButton(tr("ARM GDB Server..."), this);
    serverSettings->setToolTip(tr("View the local endpoint or configure the port for external GDB."));
    connect(serverSettings, &QPushButton::clicked, this, &ArmDebugger::configureServerRequested);
    m_status = new QLabel(tr("Disconnected"), this);
    m_status->setAlignment(Qt::AlignCenter);
    m_status->setWordWrap(true);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
    // Equal side columns keep the status centered even though the buttons have different widths.
    const int sideWidth = std::max(serverSettings->sizeHint().width(), buttons->sizeHint().width());
    footer->setColumnMinimumWidth(0, sideWidth);
    footer->setColumnMinimumWidth(2, sideWidth);
    footer->setColumnStretch(1, 1);
    footer->addWidget(serverSettings, 0, 0, Qt::AlignLeft | Qt::AlignVCenter);
    footer->addWidget(m_status, 0, 1);
    footer->addWidget(buttons, 0, 2, Qt::AlignRight | Qt::AlignVCenter);
    layout->addLayout(footer);

    connect(m_connect, &QPushButton::clicked, this, &ArmDebugger::reconnectRequested);
    connect(m_runControl, &QPushButton::clicked, this, [this] {
        if (m_client.isRunning()) m_client.interruptTarget();
        else m_client.continueTarget();
    });
    connect(m_step, &QPushButton::clicked, &m_client, &ArmGdbClient::stepTarget);
    connect(m_reset, &QPushButton::clicked, &m_client, &ArmGdbClient::resetTarget);
    connect(m_refresh, &QPushButton::clicked, this, &ArmDebugger::refreshRegisters);
    connect(addBreak, &QPushButton::clicked, this, &ArmDebugger::addBreakpoint);
    connect(removeBreak, &QPushButton::clicked, this, &ArmDebugger::removeBreakpoint);
    connect(m_disassemblyPc, &QPushButton::clicked, this, [this] { gotoDisassemblyAddress(std::nullopt); });
    connect(m_disassemblyGoto, &QPushButton::clicked, this, [this] {
        quint32 address;
        if (promptAddress(m_disassemblyAddress.value_or(m_programCounter.value_or(0)), address)) {
            gotoDisassemblyAddress(address);
        }
    });
    connect(m_disassemblyNext, &QPushButton::clicked, this, [this] {
        if (const auto next = m_disassembly->nextAddress()) gotoDisassemblyAddress(*next);
    });
    connect(m_disassemblyBack, &QPushButton::clicked, this, [this] {
        if (m_disassemblyHistory.isEmpty()) return;
        m_disassemblyAddress = m_disassemblyHistory.pop();
        ++m_disassemblyGeneration;
        refreshDisassembly();
    });
    connect(m_disassembly, &ArmDisassemblyWidget::gotoAddressRequested, this,
            [this](quint32 address) { gotoDisassemblyAddress(address); });
    connect(m_disassembly, &ArmDisassemblyWidget::moreInstructionsRequested,
            this, &ArmDebugger::loadMoreInstructions);
    connect(m_disassembly, &ArmDisassemblyWidget::showMemoryRequested, this, &ArmDebugger::gotoMemoryAddress);
    connect(m_disassembly, &ArmDisassemblyWidget::breakpointToggled, this, [this](quint32 address) {
        changeBreakpoint(address, !m_breakpointAddresses.contains(address));
    });
    connect(m_memoryGoto, &QPushButton::clicked, this, [this] {
        quint32 address;
        const quint32 selected = m_memoryValid ? m_memory->getBase() + m_memory->getOffset() : m_memoryAddress;
        if (promptAddress(selected, address)) gotoMemoryAddress(address);
    });
    connect(m_memoryPrevious, &QPushButton::clicked, this, [this] {
        gotoMemoryAddress(memoryPageBase(m_memoryAddress) - MemoryPageSize);
    });
    connect(m_memoryNext, &QPushButton::clicked, this, [this] {
        gotoMemoryAddress(memoryPageBase(m_memoryAddress) + MemoryPageSize);
    });
    connect(m_memory, &HexWidget::dataEdited, this, [this] {
        m_memoryStatus->setText(hasMemoryEdits() ? tr("RAM · Unapplied edits.")
                                                : tr("RAM · Edit bytes, then Apply."));
        updateMemoryControls();
    });
    connect(m_memoryApply, &QPushButton::clicked, this, [this] {
        if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying || !hasMemoryEdits()) return;
        m_memoryApplying = true;
        setTargetRunning(false);
        m_memoryStatus->setText(tr("Applying RAM edits…"));
        writeMemoryEdits(QByteArray(m_memory->data(), m_memory->getSize()));
    });
    connect(m_memoryDiscard, &QPushButton::clicked, this, [this] {
        m_memory->setData(m_memoryOriginal);
        refreshMemoryView();
    });
    connect(readSelected, &QPushButton::clicked, this, [this] {
        readPeripheral(m_peripherals->currentItem());
    });
    connect(m_filter, &QLineEdit::textChanged, this, &ArmDebugger::updatePeripheralFilter);
    connect(m_peripherals, &QTreeWidget::itemChanged, this,
            [this](QTreeWidgetItem *item, int column) {
        if (!m_updating && column == 3 && item->parent()) writePeripheral(item);
    });
    connect(m_peripherals, &QTreeWidget::itemDoubleClicked, this,
            [this](QTreeWidgetItem *item, int column) {
        if (column == 3 && item->parent() && item->data(0, WritableRole).toBool() &&
            m_client.isReady() && !m_client.isRunning()) {
            m_peripherals->editItem(item, column);
        }
    });
}

void ArmDebugger::populatePeripherals() {
    QHash<QString, QTreeWidgetItem *> groups;
    m_updating = true;
    for (const PeripheralRegister &reg : PeripheralRegisters) {
        const QString peripheral = QString::fromLatin1(reg.peripheral);
        QTreeWidgetItem *group = groups.value(peripheral);
        if (!group) {
            group = new QTreeWidgetItem(m_peripherals, {peripheral});
            QFont font = group->font(0);
            font.setBold(true);
            group->setFont(0, font);
            groups.insert(peripheral, group);
        }
        auto *item = new QTreeWidgetItem(group);
        item->setText(0, QString::fromLatin1(reg.name));
        item->setText(1, formatValue(reg.address, 4));
        item->setText(2, QString::number(reg.width));
        item->setText(4, reg.writable ? QStringLiteral("R/W") : QStringLiteral("R"));
        item->setText(5, QString::fromLatin1(reg.description));
        item->setData(0, AddressRole, reg.address);
        item->setData(0, WidthRole, reg.width);
        item->setData(0, WritableRole, reg.writable);
        item->setData(0, AutomaticRole, reg.automatic);
        Qt::ItemFlags flags = item->flags();
        if (reg.writable) flags |= Qt::ItemIsEditable;
        item->setFlags(flags);
    }
    m_updating = false;
    m_peripherals->expandAll();
}

void ArmDebugger::clearRegisterValues() {
    m_updating = true;
    for (int row = 0; row < m_registers->rowCount(); ++row) {
        m_registers->item(row, 1)->setText(QStringLiteral("--------"));
    }
    for (int row = 0; row < m_peripherals->topLevelItemCount(); ++row) {
        const QTreeWidgetItem *group = m_peripherals->topLevelItem(row);
        for (int child = 0; child < group->childCount(); ++child) {
            QTreeWidgetItem *item = group->child(child);
            item->setText(3, item->data(0, AutomaticRole).toBool() ? QStringLiteral("--------") : tr("<manual read>"));
        }
    }
    m_updating = false;
}

void ArmDebugger::setTargetRunning(bool running) {
    const bool connected = m_client.isReady();
    const bool halted = connected && !running && !m_memoryApplying;
    const bool showHalt = !connected || running;
    m_connect->setEnabled(!connected);
    m_runControl->setText(showHalt ? tr("Halt") : tr("Continue"));
    m_runControl->setIcon(QIcon(showHalt ? QStringLiteral(":/icons/resources/icons/stop.png")
                                        : QStringLiteral(":/icons/resources/icons/run.png")));
    m_runControl->setEnabled(connected && (running || halted));
    m_step->setEnabled(halted);
    m_reset->setEnabled(halted);
    m_refresh->setEnabled(halted);
    m_autoRefresh->setEnabled(halted);
    m_registers->setEditTriggers(halted
                                 ? QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed
                                 : QAbstractItemView::NoEditTriggers);
    m_peripherals->setEditTriggers(QAbstractItemView::NoEditTriggers);
    if (running) {
        m_cycles.reset();
        ++m_memoryGeneration;
        m_memoryValid = false;
        m_peripheralReads.clear();
        m_programCounter.reset();
        ++m_disassemblyGeneration;
        if (connected) {
            m_memoryStatus->setText(tr("Halt the ARM target to refresh memory."));
            m_disassemblyStatus->setText(tr("Halt the ARM target to refresh disassembly."));
        }
    } else if (hasMemoryEdits()) {
        m_memoryStatus->setText(tr("RAM · Unapplied edits."));
    }
    updateCycleCount();
    updateMemoryControls();
    updateDisassemblyControls();
}

void ArmDebugger::refreshRegisters() {
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying) return;
    m_client.requestCycleCount();
    m_client.requestRegisters();
    refreshPeripherals();
}

void ArmDebugger::updateCycleCount() {
    m_cycleCount->setText(m_cycles ? QString::number(*m_cycles - m_cycleBaseline) : QStringLiteral("—"));
    m_zeroCycles->setEnabled(m_cycles.has_value());
}

void ArmDebugger::refreshPeripherals() {
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying ||
        m_peripheralRefreshInFlight || m_tabs->currentWidget() != m_peripheralTab) return;
    for (int groupIndex = 0; groupIndex < m_peripherals->topLevelItemCount(); ++groupIndex) {
        QTreeWidgetItem *group = m_peripherals->topLevelItem(groupIndex);
        for (int childIndex = 0; childIndex < group->childCount(); ++childIndex) {
            QTreeWidgetItem *item = group->child(childIndex);
            if (item->data(0, AutomaticRole).toBool() && !item->isHidden() && !group->isHidden()) {
                m_peripheralReads.enqueue(item);
            }
        }
    }
    refreshNextPeripheral();
}

void ArmDebugger::refreshNextPeripheral() {
    if (m_peripheralReads.isEmpty() || m_memoryApplying) return;
    // Send one background read at a time so Halt/Step and user reads can get through.
    m_peripheralRefreshInFlight = true;
    readPeripheral(m_peripheralReads.dequeue(), [this] {
        m_peripheralRefreshInFlight = false;
        if (m_client.isReady() && !m_client.isRunning()) refreshNextPeripheral();
    });
}

void ArmDebugger::readPeripheral(QTreeWidgetItem *item, std::function<void()> completed) {
    if (!item || !item->parent() || !m_client.isReady() || m_client.isRunning() || m_memoryApplying) return;
    const quint32 address = item->data(0, AddressRole).toUInt();
    const quint32 width = item->data(0, WidthRole).toUInt();
    m_client.readMemory(address, width, [this, item, completed = std::move(completed)]
                        (bool success, const QByteArray &data) {
        if (m_client.isReady() && !m_client.isRunning()) {
            m_updating = true;
            item->setText(3, success ? formatValue(littleEndianValue(data), data.size()) : tr("<unavailable>"));
            m_updating = false;
        }
        if (completed) completed();
    });
}

void ArmDebugger::updatePeripheralFilter(const QString &filter) {
    const QString needle = filter.trimmed();
    QTreeWidgetItem *firstMatch = nullptr;
    int matchCount = 0;
    for (int groupIndex = 0; groupIndex != m_peripherals->topLevelItemCount(); ++groupIndex) {
        QTreeWidgetItem *group = m_peripherals->topLevelItem(groupIndex);
        for (int childIndex = 0; childIndex != group->childCount(); ++childIndex) {
            QTreeWidgetItem *item = group->child(childIndex);
            item->setSelected(false);
            const bool match = !needle.isEmpty() &&
                (group->text(0) + QLatin1Char(' ') + item->text(0) + QLatin1Char(' ') + item->text(5))
                    .contains(needle, Qt::CaseInsensitive);
            if (match) {
                if (!firstMatch) firstMatch = item;
                ++matchCount;
            }
        }
    }
    if (firstMatch) {
        firstMatch->parent()->setExpanded(true);
        m_peripherals->setCurrentItem(firstMatch);
        m_peripherals->scrollToItem(firstMatch, QAbstractItemView::PositionAtCenter);
        m_status->setText(tr("Found %1 matching ARM peripheral register(s)").arg(matchCount));
    } else if (!needle.isEmpty()) {
        m_status->setText(tr("No matching ARM peripheral registers"));
    } else if (m_client.isReady() && !m_client.isRunning()) {
        m_status->setText(tr("Connected and halted on 127.0.0.1:%1").arg(m_serverPort));
    }
}

void ArmDebugger::writePeripheral(QTreeWidgetItem *item) {
    if (!item->data(0, WritableRole).toBool() || !m_client.isReady() ||
        m_client.isRunning() || m_memoryApplying) return;
    quint32 value = 0;
    if (!parseValue(item->text(3), value)) {
        m_status->setText(tr("Invalid peripheral register value"));
        readPeripheral(item);
        return;
    }
    const quint32 address = item->data(0, AddressRole).toUInt();
    const unsigned int width = item->data(0, WidthRole).toUInt();
    m_client.writeMemory(address, littleEndianBytes(value, width), [this, item](bool success) {
        if (success) readPeripheral(item);
        else m_status->setText(tr("ARM peripheral write failed"));
    });
}

void ArmDebugger::gotoMemoryAddress(quint32 address) {
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying) return;
    if (hasMemoryEdits()) {
        m_tabs->setCurrentWidget(m_memoryTab);
        m_memoryStatus->setText(tr("Apply or discard RAM edits before going to another address."));
        return;
    }
    m_memoryAddress = address;
    ++m_memoryGeneration;
    m_memoryMoveCursor = true;
    m_tabs->setCurrentWidget(m_memoryTab);
    refreshMemoryView();
}

void ArmDebugger::refreshMemoryView() {
    if (m_tabs->currentWidget() != m_memoryTab || !m_client.isReady() || m_client.isRunning() ||
        m_memoryApplying || hasMemoryEdits()) return;
    m_memoryValid = false;
    const quint32 address = memoryPageBase(m_memoryAddress);
    m_memoryStatus->setText(tr("Reading memory at %1…").arg(formatValue(address, 4)));
    updateMemoryControls();
    if (m_memoryReadPending) return;

    m_memoryReadPending = true;
    const MemoryRegion *region = memoryRegion(address);
    const quint32 size = region ? MemoryPageSize : 4;
    m_client.readMemory(address, size, [this, address, generation = m_memoryGeneration]
                        (bool success, const QByteArray &data) {
        m_memoryReadPending = false;
        if (!m_client.isReady() || m_client.isRunning()) return;
        if (generation != m_memoryGeneration) {
            refreshMemoryView();
            return;
        }
        m_memoryValid = success;
        m_memoryOriginal = data;
        m_memory->setBase(address);
        m_memory->setData(data);
        if (success) {
            if (m_memoryMoveCursor) m_memory->setOffset(static_cast<int>(m_memoryAddress - address));
            m_memoryMoveCursor = false;
            if (const MemoryRegion *loadedRegion = memoryRegion(address)) {
                m_memoryStatus->setText(loadedRegion->writable ? tr("RAM · Edit bytes, then Apply.")
                                                               : tr("Flash · Read-only"));
            } else {
                m_memoryStatus->setText(tr("Read-only · Use Peripherals to edit hardware registers."));
            }
        } else {
            m_memoryStatus->setText(tr("Memory at %1 is unavailable.").arg(formatValue(address, 4)));
        }
        updateMemoryControls();
    });
}

bool ArmDebugger::hasMemoryEdits() const {
    return QByteArrayView(m_memory->data(), m_memory->getSize()) != QByteArrayView(m_memoryOriginal);
}

void ArmDebugger::updateMemoryControls() {
    const bool halted = m_client.isReady() && !m_client.isRunning() && !m_memoryApplying;
    const bool edited = hasMemoryEdits();
    const MemoryRegion *region = memoryRegion(m_memoryAddress);
    const quint32 base = memoryPageBase(m_memoryAddress);
    const bool navigate = halted && !edited;
    m_memoryGoto->setEnabled(navigate);
    m_memoryPrevious->setEnabled(navigate && region && base > region->begin);
    m_memoryNext->setEnabled(navigate && region && base + MemoryPageSize < region->end);
    m_memoryApply->setEnabled(halted && edited);
    m_memoryDiscard->setEnabled(halted && edited);
    m_memory->setReadOnly(!halted || !m_memoryValid || !region || !region->writable);
}

void ArmDebugger::writeMemoryEdits(const QByteArray &edits, qsizetype start) {
    while (start < edits.size() && edits[start] == m_memoryOriginal[start]) ++start;
    if (start == edits.size()) {
        verifyMemoryEdits(edits, true);
        return;
    }
    qsizetype end = start + 1;
    while (end < edits.size() && edits[end] != m_memoryOriginal[end]) ++end;
    m_client.writeMemory(m_memory->getBase() + static_cast<quint32>(start), edits.sliced(start, end - start),
                         [this, edits, end](bool success) {
        if (!m_client.isReady()) return;
        if (success) writeMemoryEdits(edits, end);
        else verifyMemoryEdits(edits, false);
    });
}

void ArmDebugger::verifyMemoryEdits(const QByteArray &edits, bool writesSucceeded) {
    m_client.readMemory(m_memory->getBase(), edits.size(), [this, edits, writesSucceeded]
                        (bool success, const QByteArray &data) {
        if (!m_client.isReady()) return;
        m_memoryApplying = false;
        m_memoryValid = success;
        if (success) {
            m_memoryOriginal = data;
            m_memory->setData(data);
            m_memoryStatus->setText(writesSucceeded && data == edits
                ? tr("RAM edits applied.")
                : tr("Some RAM edits could not be applied. The grid shows the current bytes."));
        } else {
            m_memoryOriginal.clear();
            m_memory->setData({});
            m_memoryStatus->setText(tr("Could not read back RAM after writing."));
        }
        setTargetRunning(false);
        refreshDisassembly();
    });
}

bool ArmDebugger::promptAddress(quint32 initial, quint32 &address) {
    bool accepted = false;
    QString input = QInputDialog::getText(this, tr("Go to Address"), tr("Hexadecimal address:"),
                                          QLineEdit::Normal, formatValue(initial, 4), &accepted).trimmed();
    if (!accepted) return false;
    if (!input.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        input.prepend(QStringLiteral("0x"));
    }
    if (parseValue(input, address)) return true;
    m_status->setText(tr("Invalid ARM address"));
    return false;
}

void ArmDebugger::gotoDisassemblyAddress(std::optional<quint32> address) {
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying) return;
    if (address) *address &= ~1u;
    if (m_disassemblyAddress != address) {
        m_disassemblyHistory.push(m_disassemblyAddress);
        m_disassemblyAddress = address;
    }
    ++m_disassemblyGeneration;
    refreshDisassembly();
}

void ArmDebugger::refreshDisassembly() {
    if (m_tabs->currentWidget() != m_cpuTab || !m_client.isReady() || m_client.isRunning() ||
        m_memoryApplying || !m_programCounter) return;
    const quint32 address = m_disassemblyAddress.value_or(*m_programCounter);
    m_disassembly->clear();
    const auto *region = memoryRegion(address);
    if (!region) {
        m_disassemblyStatus->setText(tr("No executable memory at %1.").arg(formatValue(address, 4)));
        updateDisassemblyControls();
        return;
    }
    m_disassemblyStatus->setText(tr("Reading Thumb instructions at %1…").arg(formatValue(address, 4)));
    if (m_disassemblyReadPending) {
        updateDisassemblyControls();
        return;
    }

    m_disassemblyReadPending = true;
    updateDisassemblyControls();
    const quint32 size = std::min(DisassemblyWindowSize, region->end - address);
    m_client.readMemory(address, size, [this, address, generation = m_disassemblyGeneration]
                        (bool success, const QByteArray &data) {
        m_disassemblyReadPending = false;
        if (!m_client.isReady() || m_client.isRunning() || !m_programCounter) return;
        if (generation != m_disassemblyGeneration) {
            refreshDisassembly();
            return;
        }
        if (success) {
            m_disassembly->setInstructions(address, data, *m_programCounter);
            m_disassemblyStatus->setText(tr("Thumb · %1").arg(formatValue(address, 4)));
        } else {
            m_disassemblyStatus->setText(tr("Could not read instructions at %1.").arg(formatValue(address, 4)));
        }
        updateDisassemblyControls();
    });
}

void ArmDebugger::loadMoreInstructions(DisassemblyDirection direction) {
    const auto first = m_disassembly->firstAddress();
    if (!first || m_disassemblyReadPending || !m_client.isReady() || m_client.isRunning() ||
        m_memoryApplying || !m_programCounter) return;
    const auto *region = memoryRegion(*first);
    if (!region) return;

    quint32 size;
    quint32 address;
    if (direction == DisassemblyDirection::Previous) {
        size = std::min(DisassemblyWindowSize, *first - region->begin);
        address = *first - size;
    } else {
        const auto next = m_disassembly->nextAddress();
        if (!next || *next >= region->end) return;
        size = std::min(DisassemblyWindowSize, region->end - *next);
        address = *next;
    }
    if (!size) return;

    m_disassemblyReadPending = true;
    updateDisassemblyControls();
    m_client.readMemory(address, size, [this, address, first, direction, generation = m_disassemblyGeneration]
                        (bool success, const QByteArray &data) {
        m_disassemblyReadPending = false;
        if (!m_client.isReady() || m_client.isRunning() || !m_programCounter) return;
        if (generation != m_disassemblyGeneration || m_disassembly->firstAddress() != first) {
            refreshDisassembly();
            return;
        }
        if (success) {
            if (direction == DisassemblyDirection::Previous) {
                m_disassembly->prependInstructions(address, data);
            } else {
                m_disassembly->appendInstructions(address, data);
            }
            m_disassemblyStatus->setText(tr("Thumb · %1").arg(formatValue(*m_disassembly->firstAddress(), 4)));
        } else {
            m_disassemblyStatus->setText(tr("Could not read instructions at %1.").arg(formatValue(address, 4)));
        }
        updateDisassemblyControls();
    });
}

void ArmDebugger::updateDisassemblyControls() {
    const bool halted = m_client.isReady() && !m_client.isRunning() && !m_memoryApplying && m_programCounter.has_value();
    const auto first = m_disassembly->firstAddress();
    const auto next = m_disassembly->nextAddress();
    const auto *region = first ? memoryRegion(*first) : nullptr;
    const bool ready = halted && !m_disassemblyReadPending;
    const bool previousAvailable = ready && region && *first > region->begin;
    const bool nextAvailable = ready && region && next && *next < region->end;
    m_disassembly->setEnabled(ready);
    m_disassembly->setScrollAvailability(previousAvailable, nextAvailable);
    m_disassemblyGoto->setEnabled(halted);
    m_disassemblyPc->setEnabled(halted);
    m_disassemblyBack->setEnabled(halted && !m_disassemblyHistory.isEmpty());
    m_disassemblyNext->setEnabled(nextAvailable);
}

void ArmDebugger::addBreakpoint() {
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying) return;
    quint32 address;
    if (promptAddress(m_programCounter.value_or(0), address)) changeBreakpoint(address, true);
}

void ArmDebugger::removeBreakpoint() {
    const int row = m_breakpoints->currentRow();
    if (row >= 0) changeBreakpoint(m_breakpoints->item(row, 0)->data(Qt::UserRole).toUInt(), false);
}

void ArmDebugger::changeBreakpoint(quint32 address, bool insert) {
    address &= ~1u;
    if (!m_client.isReady() || m_client.isRunning() || m_memoryApplying ||
        m_pendingBreakpoints.contains(address) || m_breakpointAddresses.contains(address) == insert) return;
    m_pendingBreakpoints.insert(address);
    if (insert) m_client.addBreakpoint(address);
    else m_client.removeBreakpoint(address);
}

bool ArmDebugger::parseValue(const QString &text, quint32 &value) {
    QString input = text.trimmed();
    int base = 10;
    if (input.startsWith(QStringLiteral("0x"), Qt::CaseInsensitive)) {
        input.remove(0, 2);
        base = 16;
    }
    bool valid = false;
    const qulonglong parsed = input.toULongLong(&valid, base);
    if (!valid || parsed > (std::numeric_limits<quint32>::max)()) return false;
    value = static_cast<quint32>(parsed);
    return true;
}

QString ArmDebugger::formatValue(quint32 value, unsigned int width) {
    return QStringLiteral("0x%1").arg(value, static_cast<int>(width * 2), 16, QLatin1Char('0'));
}

quint32 ArmDebugger::littleEndianValue(const QByteArray &data) {
    quint32 value = 0;
    for (qsizetype index = 0; index != data.size() && index != 4; ++index) {
        value |= static_cast<quint32>(static_cast<unsigned char>(data[index])) << (index * 8);
    }
    return value;
}

QByteArray ArmDebugger::littleEndianBytes(quint32 value, unsigned int width) {
    QByteArray data(width, Qt::Uninitialized);
    for (unsigned int index = 0; index != width; ++index) {
        data[index] = static_cast<char>(value >> (index * 8));
    }
    return data;
}
