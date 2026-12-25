#include "mainwindow.h"
#ifdef COPROC_DEBUG_SUPPORT
#include "armdebugger.h"
#include "armgdbserver.h"
#endif
#include "ui_mainwindow.h"
#include "utils.h"
#include "sendinghandler.h"
#include "visualizerwidget.h"
#include "dockwidget.h"
#include "basiccodeviewerwindow.h"
#include "capture/animated-png.h"
#include "keypad/qtkeypadbridge.h"
#include "tibasicutils.h"
#include "tivars_lib_cpp/tivars_lib_cpp.hpp"
#include "../../core/emu.h"
#include "../../core/debug/gdbstub.h"
#include "../../core/asic.h"
#include "../../core/cpu.h"
#include "../../core/coproc.h"
#include "../../core/mem.h"
#include "../../core/extras.h"
#include "../../core/keypad.h"
#include "../../core/link.h"
#include "../../tests/autotester/crc32.hpp"
#include "../../tests/autotester/autotester.h"

#include <QtCore/QBuffer>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QLocale>
#include <QtCore/QProcess>
#include <QtCore/QRegularExpression>
#include <QtGui/QFont>
#include <QtGui/QPalette>
#include <QtGui/QColor>
#include <QtGui/QWindow>
#include <QtGui/QDesktopServices>
#include <QtGui/QClipboard>
#include <QtGui/QScreen>
#include <QtGui/QShortcut>
#include <QtWidgets/QButtonGroup>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QStyle>
#include <QtGui/QStyleHints>
#include <QtWidgets/QStyleFactory>
#include <QtNetwork/QNetworkReply>
#include <QtCore/QSignalBlocker>
#include <QtCore/QScopedValueRollback>
#include <QtCore/QTemporaryFile>
#include <fstream>
#include <iostream>
#include <cmath>
#include <memory>
#ifdef Q_OS_MACOS
# include "os/mac/kdmactouchbar.h"
#endif

Q_DECLARE_METATYPE(calc_var_t)
Q_DECLARE_METATYPE(emu_state_t)
Q_DECLARE_METATYPE(emu_data_t)

#ifdef _MSC_VER
# include <direct.h>
# define chdir _chdir
#else
# include <unistd.h>
#endif

using namespace Qt::StringLiterals;

namespace {
sol::table luaStringList(sol::table &payload, const QStringList &values) {
    sol::state_view lua(payload.lua_state());
    sol::table result = lua.create_table(static_cast<int>(values.size()), 0);
    for (int index = 0; index < values.size(); ++index) result[index + 1] = values[index].toStdString();
    return result;
}
}

MainWindow::MainWindow(CEmuOpts &cliOpts, QWidget *p) : QMainWindow(p), ui(new Ui::MainWindow), opts(cliOpts) {
    keypadBridge = new QtKeypadBridge(this); // This must be before setupUi for some reason >.>

    // setup translations
    if (m_appTranslator.load(QLocale::system(), QStringLiteral(":/i18n/i18n/"))) {
        qApp->installTranslator(&m_appTranslator);
    }

    // setting metatypes
    qRegisterMetaType<QList<int>>("QList<int>");
    qRegisterMetaType<QList<bool>>("QList<bool>");

    ui->setupUi(this);

    {
        QSignalBlocker blocker(ui->comboTheme);
        ui->comboTheme->setCurrentIndex(static_cast<int>(m_themePreference));
    }
    connect(ui->comboTheme, &QComboBox::currentIndexChanged, this, &MainWindow::setThemePreference);

    applyThemeFromPreference();

    setStyleSheet(QStringLiteral("QMainWindow::separator{ width: 0px; height: 0px; }"));

    m_ipcSetupResult = ipcSetup();
    if (m_ipcSetupResult != IpcSetupResult::LocalServer) {
        m_initPassed = false;
        return;
    }

#ifdef Q_OS_MACOS
    KDMacTouchBar *touchBar = new KDMacTouchBar(this);
#endif

    ui->centralWidget->hide();
    ui->statusBar->addWidget(&m_speedLabel);
    ui->statusBar->addPermanentWidget(&m_msgLabel);
    ui->statusBar->addPermanentWidget(&m_fpsLabel);

    m_watchpoints = ui->watchpoints;
    m_breakpoints = ui->breakpoints;
    m_ports = ui->ports;
    m_watchpoints->setColumnHidden(WATCH_HITS_COL, true);
    m_disasm = ui->disasm;
    m_disasm->installEventFilter(this);

    ui->console->setMaximumBlockCount(1000);

    setWindowTitle(QStringLiteral("CEmu | ") + opts.idString);

    connect(keypadBridge, &QtKeypadBridge::keyStateChanged, ui->keypadWidget, &KeypadWidget::changeKeyState);
    connect(keypadBridge, &QtKeypadBridge::keyStateChanged, this, [this](KeyCode key, bool pressed, bool repeat) {
        emitLuaEvent("key", [key, pressed, repeat](sol::table &payload) {
            payload["row"] = key.row();
            payload["column"] = key.col();
            payload["pressed"] = pressed;
            payload["repeat"] = repeat;
        });
    });
    connect(keypadBridge, &QtKeypadBridge::sendKeys, &emu, &EmuThread::enqueueKeys);
    connect(ui->lcd, &LCDWidget::updateLcd, this, [this](double fps) {
        emitLuaEvent("frame", [fps](sol::table &payload) { payload["fps"] = fps; });
    });
    installEventFilter(keypadBridge);

    ui->centralWidget->installEventFilter(keypadBridge);
    ui->screenWidget->installEventFilter(keypadBridge);
    ui->tabWidget->installEventFilter(keypadBridge);

    // Same for all the tabs/docks (iterate over them instead of hardcoding their names)
    // ... except the Lua scripting one, which has things that can be used while emulation isn't paused
    for (const auto &tab : ui->tabWidget->children()[0]->children()) {
        if (tab == ui->scriptingWidget) {
            continue;
        }
        tab->installEventFilter(keypadBridge);
    }


    m_btnCancelTranser = new QPushButton(this);
    m_progressBar = new QProgressBar(this);
    m_progressBar->setMaximumHeight(ui->statusBar->height() / 2);
    ui->statusBar->addWidget(m_progressBar);
    ui->statusBar->addWidget(m_btnCancelTranser);
    sendingHandler = new SendingHandler(this, m_btnCancelTranser, m_progressBar, ui->varLoadedView);

    m_varTableModel = new VarTableModel(ui->emuVarView);
    m_varTableSortFilterModel = new VarTableSortFilterModel(m_varTableModel);
    connect(m_varTableModel, &VarTableModel::watchedVariablesChanged, this, [this] {
        if (guiDebugBasic) {
            debugBasicReconfigure(true);
        }
    });
    ui->emuVarView->setModel(m_varTableSortFilterModel);
    ui->emuVarView->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    ui->emuVarView->sortByColumn(VarTableModel::VAR_NAME_COL, Qt::AscendingOrder);
    ui->filterVarList->setItemData(0, -1);
    for (int varType = CALC_VAR_TYPE_REAL; varType < CALC_VAR_TYPE_OPERATING_SYSTEM; varType++) {
        if ((varType >= CALC_VAR_TYPE_UNDEF && varType <= CALC_VAR_TYPE_APP) ||
            varType != calc_var_normalized_type((calc_var_type_t)varType))
            continue;
        QString varTypeName = calc_var_type_names[varType];
        if (!varTypeName.contains(QStringLiteral("Unknown")) &&
            !varTypeName.contains(QStringLiteral("Temp")) &&
            !varTypeName.contains(QStringLiteral("New"))) {
            ui->filterVarList->addItem(varTypeName.replace(QStringLiteral("Real"), QStringLiteral("Real/Complex")), varType);
        }
    }
    // Scrollbar truncates text for some reason, so just show all items
    ui->filterVarList->setMaxVisibleItems(ui->filterVarList->count());
    connect(ui->filterVarList, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged),
        m_varTableSortFilterModel, [this](int index) { m_varTableSortFilterModel->setTypeFilter(ui->filterVarList->itemData(index).toInt()); });

    // emulator -> gui (Should be queued)
    connect(&emu, &EmuThread::consoleStr, this, &MainWindow::consoleStr, Qt::UniqueConnection);
    connect(&emu, &EmuThread::consoleClear, this, &MainWindow::consoleClear, Qt::QueuedConnection);
    connect(&emu, &EmuThread::sendAsicRevInfo, this, &MainWindow::showAsicRevInfo, Qt::QueuedConnection);
    connect(&emu, &EmuThread::sendSpeed, this, &MainWindow::showEmuSpeed, Qt::QueuedConnection);
    connect(&emu, &EmuThread::debugDisable, this, &MainWindow::debugDisable, Qt::QueuedConnection);
    connect(&emu, &EmuThread::debugCommand, this, &MainWindow::debugCommand, Qt::QueuedConnection);
    connect(&emu, &EmuThread::saved, this, &MainWindow::emuSaved, Qt::QueuedConnection);
    connect(&emu, &EmuThread::loaded, this, &MainWindow::emuCheck, Qt::QueuedConnection);
    connect(&emu, &EmuThread::blocked, this, &MainWindow::emuBlocked, Qt::QueuedConnection);
    connect(&emu, &EmuThread::tested, this, &MainWindow::autotesterTested, Qt::QueuedConnection);
    connect(&emu, &EmuThread::autotestPrepared, this, [this](bool success) {
        if (m_autotesterState != AutotesterState::Booting) {
            return;
        }
        if (success && guiEmuValid) {
            autotesterRun();
        } else {
            autotesterSetBusy(false);
        }
    }, Qt::QueuedConnection);
    connect(&emu, &EmuThread::dateTimeSet, this, [this](bool success) {
        if (success) {
            ui->statusBar->showMessage(tr("Calculator date and time set from computer"), 3000);
        } else {
            QMessageBox::critical(this, MSG_ERROR, tr("Unable to set calculator date and time"));
        }
    }, Qt::QueuedConnection);

    // console actions
    connect(ui->buttonConsoleclear, &QPushButton::clicked, ui->console, &QPlainTextEdit::clear);
    connect(ui->radioDock, &QRadioButton::clicked, this, &MainWindow::consoleModified);
    connect(ui->radioConsole, &QRadioButton::clicked, this, &MainWindow::consoleModified);
    auto addConsoleShortcut = [this](const QKeySequence &sequence, void (MainWindow::*slot)()) {
        auto *shortcut = new QShortcut(sequence, ui->console);
        shortcut->setContext(Qt::WidgetWithChildrenShortcut);
        connect(shortcut, &QShortcut::activated, this, slot);
    };
    addConsoleShortcut(QKeySequence::Find, &MainWindow::consoleSearch);
    QList<QKeySequence> consoleFindNextKeys = QKeySequence::keyBindings(QKeySequence::FindNext);
    const QKeySequence f3(Qt::Key_F3);
    if (!consoleFindNextKeys.contains(f3)) {
        consoleFindNextKeys.append(f3);
    }
    for (const QKeySequence &sequence : consoleFindNextKeys) {
        addConsoleShortcut(sequence, &MainWindow::consoleFindNext);
    }

    // debug actions
    connect(ui->buttonRun, &QPushButton::clicked, this, &MainWindow::debugToggle);
    connect(ui->checkADLDisasm, &QCheckBox::stateChanged, this, &MainWindow::disasmUpdate);
    connect(ui->checkADLStack, &QCheckBox::stateChanged, this, &MainWindow::stackUpdate);
    connect(ui->checkADL, &QCheckBox::stateChanged, [this]{ disasmUpdate(); stackUpdate(); });
    connect(ui->buttonAddPort, &QPushButton::clicked, this, &MainWindow::portAddSlot);
    connect(ui->buttonAddBreakpoint, &QPushButton::clicked, this, &MainWindow::breakAddSlot);
    connect(ui->buttonAddWatchpoint, &QPushButton::clicked, this, &MainWindow::watchAddSlot);
    connect(ui->buttonStepIn, &QPushButton::clicked, this, &MainWindow::stepIn);
    connect(ui->buttonStepOver, &QPushButton::clicked, this, &MainWindow::stepOver);
    connect(ui->buttonStepNext, &QPushButton::clicked, this, &MainWindow::stepNext);
    connect(ui->buttonStepOut, &QPushButton::clicked, this, &MainWindow::stepOut);
    connect(ui->buttonUntilRet, &QPushButton::clicked, this, &MainWindow::stepUntilRet);
    connect(ui->buttonGoto, &QPushButton::clicked, this, &MainWindow::gotoPressed);
    connect(ui->console, &QWidget::customContextMenuRequested, this, &MainWindow::contextConsole);
    connect(m_disasm, &QWidget::customContextMenuRequested, this, &MainWindow::contextDisasm);
    connect(ui->vatView, &QWidget::customContextMenuRequested, this, &MainWindow::contextVat);
    connect(ui->opView, &QWidget::customContextMenuRequested, this, &MainWindow::contextOp);
    connect(ui->opStack, &QWidget::customContextMenuRequested, this, &MainWindow::contextOp);
    connect(ui->fpStack, &QWidget::customContextMenuRequested, this, &MainWindow::contextOp);
    connect(m_ports, &QTableWidget::itemChanged, this, &MainWindow::portModified);
    connect(m_ports, &QTableWidget::currentItemChanged, this, &MainWindow::portSetPrev);
    connect(m_ports, &QTableWidget::itemPressed, [this](QTableWidgetItem *item){ portSetPrev(item, Q_NULLPTR); });
    connect(m_breakpoints, &QTableWidget::itemChanged, this, &MainWindow::breakModified);
    connect(m_breakpoints, &QTableWidget::currentItemChanged, this, &MainWindow::breakSetPrev);
    connect(m_breakpoints, &QTableWidget::itemPressed, [this](QTableWidgetItem *item){ breakSetPrev(item, Q_NULLPTR); });
    connect(m_breakpoints, &QWidget::customContextMenuRequested, this, &MainWindow::contextBreakpoint);
    connect(m_watchpoints, &QTableWidget::itemChanged, this, &MainWindow::watchModified);
    connect(m_watchpoints, &QTableWidget::currentItemChanged, this, &MainWindow::watchSetPrev);
    connect(m_watchpoints, &QTableWidget::itemPressed, [this](QTableWidgetItem *item){ watchSetPrev(item, Q_NULLPTR); });
    connect(m_watchpoints, &QWidget::customContextMenuRequested, this, &MainWindow::contextWatchpoint);
    connect(ui->checkCharging, &QCheckBox::toggled, this, &MainWindow::batterySetCharging);
    connect(ui->sliderBattery, &QSlider::valueChanged, this, &MainWindow::batterySet);
    connect(ui->checkAddSpace, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmSpace);
    connect(ui->checkOperandTab, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmTab);
    connect(ui->checkDisableSoftCommands, &QCheckBox::toggled, this, &MainWindow::setDebugSoftCommands);
    connect(ui->buttonZero, &QPushButton::clicked, this, &MainWindow::debugZeroCycles);
    connect(ui->buttonCertID, &QPushButton::clicked, this, &MainWindow::setCalcId);
    connect(m_disasm, &DataWidget::gotoDisasmAddress, this, &MainWindow::gotoDisasmAddr);
    connect(m_disasm, &DataWidget::gotoMemoryAddress, this, &MainWindow::gotoMemAddr);
    connect(m_disasm->verticalScrollBar(), &QScrollBar::rangeChanged, this, &MainWindow::disasmUpdateRange);

#ifdef Q_OS_MACOS
    {
        QAction *action = new QAction(ui->actionReportBug->icon(), tr("Run/Stop"));
        touchBar->addAction(action);
        connect(action, &QAction::triggered, this, &MainWindow::debugToggle);
    }
    {
        QAction *action = new QAction(ui->buttonStepIn->icon(), "in");
        touchBar->addAction(action);
        connect(action, &QAction::triggered, this, &MainWindow::stepIn);
    }
    {
        QAction *action = new QAction(ui->buttonStepOver->icon(), "over");
        touchBar->addAction(action);
        connect(action, &QAction::triggered, this, &MainWindow::stepOver);
    }
    {
        QAction *action = new QAction(ui->buttonStepNext->icon(), "next");
        touchBar->addAction(action);
        connect(action, &QAction::triggered, this, &MainWindow::stepNext);
    }
    {
        QAction *action = new QAction(ui->buttonStepOut->icon(), "out");
        touchBar->addAction(action);
        connect(action, &QAction::triggered, this, &MainWindow::stepOut);
    }
#endif

    // ctrl + click
    connect(ui->console, &QPlainTextEdit::cursorPositionChanged, [this]{ handleCtrlClickText(ui->console); });
    connect(ui->stackView, &QPlainTextEdit::cursorPositionChanged, [this]{ handleCtrlClickText(ui->stackView); });
    connect(ui->hlregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->hlregView); });
    connect(ui->bcregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->bcregView); });
    connect(ui->deregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->deregView); });
    connect(ui->ixregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->ixregView); });
    connect(ui->iyregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->iyregView); });
    connect(ui->pcregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->pcregView); });
    connect(ui->splregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->splregView); });
    connect(ui->spsregView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->spsregView); });
    connect(ui->hl_regView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->hl_regView); });
    connect(ui->bc_regView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->bc_regView); });
    connect(ui->de_regView, &QLineEdit::cursorPositionChanged, [this]{ handleCtrlClickLine(ui->de_regView); });

    // debug options
    connect(ui->buttonAddEquateFile, &QToolButton::clicked, this, &MainWindow::equatesAddDialog);
    connect(ui->buttonClearEquates, &QToolButton::clicked, this, &MainWindow::equatesClear);
    connect(ui->buttonRefreshEquates, &QToolButton::clicked, this, &MainWindow::equatesRefresh);
    connect(ui->buttonToggleBreakpoints, &QToolButton::toggled, this, &MainWindow::setDebugIgnoreBreakpoints);
    connect(ui->checkDebugResetTrigger, &QCheckBox::toggled, this, &MainWindow::setDebugResetTrigger);
    connect(ui->checkDisasmDataCol, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmDataCol);
    connect(ui->checkDisasmBoldSymbols, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmBoldSymbols);
    connect(ui->checkDisasmAddr, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmAddrCol);
    connect(ui->checkDisasmImplict, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmImplict);
    connect(ui->checkDisasmUppercase, &QCheckBox::toggled, this, &MainWindow::setDebugDisasmUppercase);
    connect(ui->checkDebugDma, &QCheckBox::toggled, this, &MainWindow::setDebugLcdDma);
    connect(ui->textSize, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::setFont);

    // debug files
    connect(ui->actionImportDebugger, &QAction::triggered, [this]{ debugImportFile(debugGetFile(false)); });
    connect(ui->actionExportDebugger, &QAction::triggered, [this]{ debugExportFile(debugGetFile(true)); });

    // linking
    connect(ui->buttonSend, &QPushButton::clicked, this, &MainWindow::varSelect);
    connect(ui->actionOpen, &QAction::triggered, this, &MainWindow::varSelect);
    connect(ui->buttonEnableVarList, &QPushButton::clicked, this, &MainWindow::varToggle);
    connect(ui->buttonRefreshVarList, &QPushButton::clicked, this, &MainWindow::varShow);
    connect(ui->buttonReceiveFile, &QPushButton::clicked, this, &MainWindow::varSaveSelected);
    connect(ui->buttonReceiveFiles, &QPushButton::clicked, this, &MainWindow::varSaveSelectedFiles);
    connect(ui->buttonResendFiles, &QPushButton::clicked, this, &MainWindow::varResend);
    connect(ui->buttonClipboardListToL1, &QPushButton::clicked, this, &MainWindow::varClipboardListToL1);

    // autotester
    connect(ui->buttonOpenJSONconfig, &QPushButton::clicked, this, &MainWindow::autotesterLoad);
    connect(ui->buttonReloadJSONconfig, &QPushButton::clicked, this, &MainWindow::autotesterReload);
    connect(ui->buttonLaunchTest, &QPushButton::clicked, this, &MainWindow::autotesterLaunch);
    connect(ui->checkBoxTestReloadROM, &QCheckBox::toggled, this, [this](bool checked) {
        ui->checkBoxTestReset->setEnabled(!checked);
    });
    connect(ui->comboBoxPresetCRC, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &MainWindow::autotesterUpdatePresets);
    connect(ui->buttonRefreshCRC, &QPushButton::clicked, this, &MainWindow::autotesterRefreshCRC);

    // usb devices
    connect(this, &MainWindow::usbUnplug, this, &MainWindow::usbUnplugged);
    m_usbConnectGroup = new QButtonGroup{this};
#ifdef LIBUSB_SUPPORT
    if (!libusb_init(&m_usbContext) && libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG)) {
        connect(this, &MainWindow::usbHotplug, this, &MainWindow::usbUpdate);
        if (libusb_hotplug_register_callback(
                    m_usbContext,
                    libusb_hotplug_event(LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED |
                                         LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT),
                    (libusb_hotplug_flag)LIBUSB_HOTPLUG_NO_FLAGS,
                    LIBUSB_HOTPLUG_MATCH_ANY,
                    LIBUSB_HOTPLUG_MATCH_ANY,
                    LIBUSB_HOTPLUG_MATCH_ANY,
                    &MainWindow::usbHotplugCallback,
                    this, &m_usbHotplugCallbackHandle) == LIBUSB_SUCCESS) {
            m_usbEventThread = new LibusbEventThread{m_usbContext, this};
            m_usbEventThread->start();
        }
    }
#endif
    usbRefresh();
    connect(ui->buttonCreateMsd, &QPushButton::clicked, this, &MainWindow::usbCreateMsd);
    connect(ui->buttonRefreshUsb, &QPushButton::clicked, this, &MainWindow::usbRefresh);

    // menubar actions
    connect(ui->actionSetup, &QAction::triggered, this, &MainWindow::runSetup);
    connect(ui->actionExit, &QAction::triggered, this, &MainWindow::close);
    connect(ui->actionScreenshot, &QAction::triggered, this, &MainWindow::screenshot);
#ifdef PNG_WRITE_APNG_SUPPORTED
    connect(ui->actionRecordAnimated, &QAction::triggered, this, &MainWindow::recordAnimated);
#endif
    connect(ui->actionSaveState, &QAction::triggered, [this]{ stateToPath(m_pathImage); });
    connect(ui->actionExportCalculatorState, &QAction::triggered, this, &MainWindow::stateToFile);
    connect(ui->actionExportRomImage, &QAction::triggered, this, &MainWindow::romExport);
    connect(ui->actionExportRamImage, &QAction::triggered, this, &MainWindow::ramExport);
    connect(ui->actionImportRamImage, &QAction::triggered, this, &MainWindow::ramImport);
    connect(ui->actionImportCalculatorState, &QAction::triggered, this, &MainWindow::stateFromFile);
    connect(ui->actionReloadROM, &QAction::triggered, [this]{ emuLoad(EMU_DATA_ROM); });
    connect(ui->actionRestoreState, &QAction::triggered, [this]{ emuLoad(EMU_DATA_IMAGE); });
    connect(ui->actionResetALL, &QAction::triggered, this, &MainWindow::resetCEmu);
    connect(ui->actionResetGUI, &QAction::triggered, this, &MainWindow::resetGui);
    connect(ui->actionResetCalculator, &QAction::triggered, this, &MainWindow::resetEmu);
    connect(ui->actionHideMenuBar, &QAction::triggered, this, &MainWindow::setMenuBarState);
    connect(ui->actionHideStatusBar, &QAction::triggered, this, &MainWindow::setStatusBarState);
    connect(ui->buttonResetCalculator, &QPushButton::clicked, this, &MainWindow::resetEmu);
    connect(ui->buttonReloadROM, &QPushButton::clicked, [this]{ emuLoad(EMU_DATA_ROM); });
    connect(ui->actionSyncDateTime, &QAction::triggered, this, [this] {
        if (guiEmuValid) {
            emu.setCurrentDateTime();
        } else {
            QMessageBox::critical(this, MSG_ERROR, tr("Unable to set date and time: no calculator is loaded"));
        }
    });

#ifdef Q_OS_MACOS
    touchBar->addSeparator();
    {
        QAction *resetAction = new QAction(ui->actionResetCalculator->icon(), tr("Reset"));
        QAction *reloadAction = new QAction(ui->actionReloadROM->icon(), tr("Reload"));
        touchBar->addActions({ resetAction, reloadAction });

        connect(resetAction, &QAction::triggered, this, [touchBar, resetAction, reloadAction, this] {
            touchBar->removeAction(resetAction);
            touchBar->removeAction(reloadAction);
            QDialogButtonBox* buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            touchBar->addDialogButtonBox(buttonBox);
            connect(buttonBox, &QDialogButtonBox::accepted, this, [touchBar, buttonBox, resetAction, reloadAction, this] {
                this->resetEmu();
                touchBar->removeDialogButtonBox(buttonBox);
                touchBar->addActions({ resetAction, reloadAction });
            });
            connect(buttonBox, &QDialogButtonBox::rejected, this, [touchBar, buttonBox, resetAction, reloadAction] {
                touchBar->removeDialogButtonBox(buttonBox);
                touchBar->addActions({ resetAction, reloadAction });
            });
        });

        connect(reloadAction, &QAction::triggered, this, [touchBar, resetAction, reloadAction, this] {
            touchBar->removeAction(resetAction);
            touchBar->removeAction(reloadAction);
            QDialogButtonBox* buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
            touchBar->addDialogButtonBox(buttonBox);
            connect(buttonBox, &QDialogButtonBox::accepted, this, [touchBar, buttonBox, resetAction, reloadAction, this] {
                this->emuLoad(EMU_DATA_ROM);
                touchBar->removeDialogButtonBox(buttonBox);
                touchBar->addActions({ resetAction, reloadAction });
            });
            connect(buttonBox, &QDialogButtonBox::rejected, this, [touchBar, buttonBox, resetAction, reloadAction] {
                touchBar->removeDialogButtonBox(buttonBox);
                touchBar->addActions({ resetAction, reloadAction });
            });
        });
    }
#endif

    // lcd flow
    connect(ui->lcd, &LCDWidget::updateLcd, this, &MainWindow::lcdUpdate, Qt::QueuedConnection);
    connect(this, &MainWindow::setLcdResponseMode, ui->lcd, &LCDWidget::setResponseMode);
    connect(this, &MainWindow::setLcdFrameskip, ui->lcd, &LCDWidget::setFrameskip);
    connect(ui->statusInterval, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::setStatusInterval);
    connect(&m_timerEmu, &QTimer::timeout, [this]{ if (std::exchange(m_timerEmuTriggered, true)) timeoutEmuSpeed(); });
    connect(&m_timerFps, &QTimer::timeout, [this]{ if (std::exchange(m_timerFpsTriggered, true)) timeoutFpsSpeed(); });
    m_watchHitTimer.setInterval(1000);
    connect(&m_watchHitTimer, &QTimer::timeout, this, &MainWindow::watchRefreshHitCounts);

    // screen capture
    connect(ui->buttonSavePNG, &QPushButton::clicked, this, &MainWindow::screenshot);
    connect(ui->buttonCopyPNG, &QPushButton::clicked, this, &MainWindow::lcdCopy);
    connect(ui->actionClipScreen, &QAction::triggered, this, &MainWindow::lcdCopy);
#ifdef PNG_WRITE_APNG_SUPPORTED
    connect(ui->buttonRecordAnimated, &QPushButton::clicked, this, &MainWindow::recordAnimated);
    connect(ui->apngSkip, &QSlider::valueChanged, this, &MainWindow::setFrameskip);
    connect(ui->checkOptimizeRecording, &QCheckBox::stateChanged, this, &MainWindow::setOptimizeRecord);
#else
    ui->actionRecordAnimated->setEnabled(false);
    ui->buttonRecordAnimated->setEnabled(false);
    ui->apngSkip->setEnabled(false);
    ui->checkOptimizeRecording->setEnabled(false);
#endif

    // about menus
    connect(ui->actionCheckForUpdates, &QAction::triggered, [this]{ checkUpdate(true); });
    connect(ui->actionAbout, &QAction::triggered, this, &MainWindow::showAbout);
    connect(ui->actionAboutQt, &QAction::triggered, qApp, &QApplication::aboutQt);
    connect(ui->actionReportBug, &QAction::triggered, []{ QDesktopServices::openUrl(QUrl("https://github.com/CE-Programming/CEmu/issues")); });

    // other gui actions
    connect(ui->checkAllowGroupDrag, &QCheckBox::stateChanged, this, &MainWindow::setDockGroupDrag);
    connect(ui->buttonRunSetup, &QPushButton::clicked, this, &MainWindow::runSetup);
    connect(ui->buttonChangeArmRom, &QPushButton::clicked, this, &MainWindow::setArmRom);
    connect(ui->buttonClearArmRom, &QPushButton::clicked, this, &MainWindow::clearArmRom);
    connect(ui->scaleLCD, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::setLcdScale);
    connect(ui->upscaleLCD, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &MainWindow::setLcdUpscale);
    connect(ui->fullscreenLCD, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &MainWindow::setLcdFullscreen);
    connect(ui->guiSkip, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::setGuiSkip);
    connect(ui->checkSkin, &QCheckBox::stateChanged, this, &MainWindow::setSkinToggle);
    connect(ui->comboBoxAsicRev, static_cast<void (QComboBox::*)(int)>(&QComboBox::currentIndexChanged), this, &MainWindow::setAsicRevision);
    connect(ui->checkPythonEdition, &QCheckBox::stateChanged, this, &MainWindow::setPythonEdition);
    connect(ui->checkKeypadGhosting, &QCheckBox::stateChanged, this, &MainWindow::setKeypadGhosting);
    connect(ui->checkDma, &QCheckBox::toggled, this, &MainWindow::setLcdDma);
    connect(ui->checkGamma, &QCheckBox::toggled, this, &MainWindow::setLcdGamma);
    connect(ui->checkResponse, &QCheckBox::toggled, this, &MainWindow::setLcdResponse);
    connect(ui->checkAlwaysOnTop, &QCheckBox::stateChanged, this, &MainWindow::setTop);
    connect(ui->emulationSpeed, &QSlider::valueChanged, this, &MainWindow::setEmuSpeed);
    connect(ui->emulationSpeedSpin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), this, &MainWindow::setEmuSpeed);
    connect(ui->checkThrottle, &QCheckBox::stateChanged, this, &MainWindow::setThrottle);
    connect(ui->checkAutoEquates, &QCheckBox::stateChanged, this, &MainWindow::setDebugAutoEquates);
    connect(ui->checkSaveRestore, &QCheckBox::stateChanged, this, &MainWindow::setAutoSave);
    connect(ui->checkPortable, &QCheckBox::stateChanged, this, &MainWindow::setPortable);
    connect(ui->checkSaveRecent, &QCheckBox::stateChanged, this, &MainWindow::setRecentSave);
    connect(ui->checkSaveLoadDebug, &QCheckBox::stateChanged, this, &MainWindow::setDebugAutoSave);
    connect(ui->buttonChangeSavedImagePath, &QPushButton::clicked, this, &MainWindow::setImagePath);
    connect(ui->buttonChangeSavedDebugPath, &QPushButton::clicked, this, &MainWindow::setDebugPath);
    connect(ui->checkFocus, &QCheckBox::stateChanged, this, &MainWindow::setFocusSetting);
    connect(ui->checkAllowAnyRev, &QCheckBox::stateChanged, this, &MainWindow::setAllowAnyRev);
    connect(ui->checkNormOs, &QCheckBox::stateChanged, this, &MainWindow::setNormalOs);
    connect(ui->flashBytes, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), ui->flashEdit, &HexWidget::setBytesPerLine);
    connect(ui->ramBytes, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), ui->ramEdit, &HexWidget::setBytesPerLine);
    connect(ui->ramAscii, &QToolButton::toggled, [this](bool set){ ui->ramEdit->setAsciiArea(set); });
    connect(ui->flashAscii, &QToolButton::toggled, [this](bool set){ ui->flashEdit->setAsciiArea(set); });
    connect(ui->ramDimZeros, &QToolButton::toggled, ui->ramEdit, &HexWidget::setDimZeroBytes);
    connect(ui->flashDimZeros, &QToolButton::toggled, ui->flashEdit, &HexWidget::setDimZeroBytes);
    connect(ui->ramDimFFs, &QToolButton::toggled, ui->ramEdit, &HexWidget::setDimFFBytes);
    connect(ui->flashDimFFs, &QToolButton::toggled, ui->flashEdit, &HexWidget::setDimFFBytes);
    connect(ui->emuVarView, &QTableView::doubleClicked, this, &MainWindow::varPressed);
    connect(ui->emuVarView, &QTableView::customContextMenuRequested, this, &MainWindow::contextVars);
    connect(ui->buttonAddSlot, &QPushButton::clicked, this, &MainWindow::stateAddNew);
    connect(ui->lcd, &LCDWidget::sendROM, this, &MainWindow::setRom);
    connect(ui->lcd, &LCDWidget::customContextMenuRequested, this, &MainWindow::contextLcd);
    connect(ui->checkUpdates, &QCheckBox::stateChanged, this, &MainWindow::setAutoUpdates);

    // languages
    connect(ui->actionEnglish,  &QAction::triggered, [this]{ translateSwitch(QLocale::English); });
    connect(ui->actionFran_ais, &QAction::triggered, [this]{ translateSwitch(QLocale::French); });
    connect(ui->actionDutch,    &QAction::triggered, [this]{ translateSwitch(QLocale::Dutch); });
    connect(ui->actionEspanol,  &QAction::triggered, [this]{ translateSwitch(QLocale::Spanish); });
    connect(ui->actionChinese,  &QAction::triggered, [this]{ translateSwitch(QLocale::Chinese); });

    // sending handler
    connect(sendingHandler, &SendingHandler::send, &emu, &EmuThread::send, Qt::QueuedConnection);
    connect(sendingHandler, &SendingHandler::cancelTransfer, &emu, &EmuThread::cancelTransfer, Qt::QueuedConnection);
    connect(&emu, &EmuThread::linkProgress, sendingHandler, &SendingHandler::linkProgress, Qt::QueuedConnection);
    connect(sendingHandler, &SendingHandler::loadProgramSymbols, this, [this](const QStringList &programs) {
        m_equatePrograms = programs;
        m_equatePrograms.removeDuplicates();
        equatesRefresh();
    });
    connect(sendingHandler, &SendingHandler::sendFinished, this, [this] { if (guiReceive) { varShow(); } });
    connect(sendingHandler, &SendingHandler::send, this, [this](const QStringList &files, int location) {
        m_luaTransferFiles = files;
        m_luaTransferLocation = location;
        m_luaTransferProgress = 0;
        m_luaTransferTotal = files.size();
        m_luaTransferCancelRequested = false;
        m_luaTransferLastSuccess = false;
        m_luaTransferStatus = QStringLiteral("sending");
        emitLuaEvent("transfer-start", [files, location](sol::table &payload) {
            payload["files"] = luaStringList(payload, files);
            payload["location"] = location;
            payload["total"] = files.size();
        });
    });
    connect(sendingHandler, &SendingHandler::transferProgress, this, [this](int amount, int total) {
        m_luaTransferProgress = amount;
        m_luaTransferTotal = total;
        emitLuaEvent("transfer-progress", [amount, total](sol::table &payload) {
            payload["amount"] = amount;
            payload["total"] = total;
            payload["fraction"] = total > 0 ? static_cast<double>(amount) / total : 0.0;
        });
    });
    connect(sendingHandler, &SendingHandler::cancelTransfer, this, [this] {
        m_luaTransferCancelRequested = true;
        m_luaTransferStatus = QStringLiteral("cancelling");
    });
    connect(sendingHandler, &SendingHandler::sendCompleted, this, [this](bool success) {
        m_luaTransferLastSuccess = success;
        m_luaTransferStatus = success ? QStringLiteral("complete")
                                      : (m_luaTransferCancelRequested ? QStringLiteral("cancelled")
                                                                      : QStringLiteral("error"));
        const std::string event = success ? "transfer-complete" : "transfer-error";
        emitLuaEvent(event, [this, success](sol::table &payload) {
            payload["success"] = success;
            payload["cancelled"] = m_luaTransferCancelRequested;
            payload["status"] = m_luaTransferStatus.toStdString();
            payload["amount"] = m_luaTransferProgress;
            payload["total"] = m_luaTransferTotal;
            payload["location"] = m_luaTransferLocation;
            payload["files"] = luaStringList(payload, m_luaTransferFiles);
        });
    });

    // memory editors
    connect(ui->buttonFlashSearch, &QPushButton::clicked, [this]{ memSearchEdit(ui->flashEdit); });
    connect(ui->buttonRamSearch, &QPushButton::clicked, [this]{ memSearchEdit(ui->ramEdit); });
    connect(ui->buttonFlashGoto, &QPushButton::clicked, this, &MainWindow::flashGotoPressed);
    connect(ui->buttonRamGoto, &QPushButton::clicked, this, &MainWindow::ramGotoPressed);
    connect(ui->buttonFlashSync, &QToolButton::clicked, this, &MainWindow::flashSyncPressed);
    connect(ui->buttonRamSync, &QToolButton::clicked, this, &MainWindow::ramSyncPressed);
    connect(ui->flashEdit, &HexWidget::customContextMenuRequested, this, &MainWindow::contextMem);
    connect(ui->ramEdit, &HexWidget::customContextMenuRequested, this, &MainWindow::contextMem);
    connect(ui->flashEdit, &HexWidget::focused, [this] { m_memWidget = Q_NULLPTR; });
    connect(ui->ramEdit, &HexWidget::focused, [this] { m_memWidget = Q_NULLPTR; });
    m_memRefreshTimer.setInterval(250);
    m_memRefreshTimer.setTimerType(Qt::CoarseTimer);
    connect(&m_memRefreshTimer, &QTimer::timeout, this, &MainWindow::memLiveRefresh);
    connect(ui->checkFlashLiveRefresh, &QCheckBox::toggled, this, &MainWindow::setMemLiveRefresh);
    connect(ui->checkRamLiveRefresh, &QCheckBox::toggled, this, &MainWindow::setMemLiveRefresh);
    updateMemoryGuiState(guiDebug);

    // keymap
    connect(ui->radioNaturalKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radioCEmuKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radioTilEmKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radioWabbitemuKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radiojsTIfiedKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radioSmartPadKeys, &QRadioButton::clicked, this, &MainWindow::keymapChanged);
    connect(ui->radioCustomKeys, &QRadioButton::clicked, this, &MainWindow::keymapCustomSelected);

    // keypad
    connect(ui->buttonTrueBlue, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonDenim, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonPink, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonPlum, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonRed, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonLightning, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonGolden, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonWhite, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonBlack, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonSilver, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonSpaceGrey, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonCoral, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonMint, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonRoseGold, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonMatteBlack, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonTangentTeal, &QPushButton::clicked, this, &MainWindow::keypadChanged);
    connect(ui->buttonTotallyTeal, &QPushButton::clicked, this, &MainWindow::keypadChanged);

    // gui configurations
    connect(ui->actionExportWindowConfig, &QAction::triggered, this, &MainWindow::guiExport);
    connect(ui->actionImportWindowConfig, &QAction::triggered, this, &MainWindow::guiImport);

    // keypad mappings
    connect(ui->actionExportKeypadMapping, &QAction::triggered, this, &MainWindow::keymapExport);
    connect(ui->buttonShowKeyBindings, &QToolButton::toggled, this, &MainWindow::setKeypadMappingLabels);

    // application state
    connect(qGuiApp, &QGuiApplication::applicationStateChanged, this, &MainWindow::pauseEmu);

    // process communication
    connect(ui->actionNew, &QAction::triggered, this, &MainWindow::ipcSpawn);
    connect(ui->actionChangeID, &QAction::triggered, this, &MainWindow::ipcSetId);
    connect(&com, &InterCom::readDone, this, &MainWindow::ipcReceived);

    // docks
    translateExtras(TRANSLATE_INIT);
    m_actionToggleUI = new QAction(MSG_EDIT_UI, this);
    m_actionToggleUI->setCheckable(true);
    connect(m_actionToggleUI, &QAction::triggered, [this]{ setUIEditMode(!m_uiEditMode); });

    m_actionAddMemory = new QAction(MSG_ADD_MEMORY, this);
    connect(m_actionAddMemory, &QAction::triggered, [this]{ addMemDock(randomString(20), 8, true); });

    m_actionAddVisualizer = new QAction(MSG_ADD_VISUALIZER, this);
    connect(m_actionAddVisualizer, &QAction::triggered, [this]{ addVisualizerDock(randomString(20), QString()); });

    // already have action for key history
    connect(ui->actionKeyHistory, &QAction::triggered, [this]{ addKeyHistoryDock(randomString(20), 9); });

    // shortcut connections
    m_shortcutStepIn = new QShortcut(QKeySequence(Qt::Key_F6), this);
    m_shortcutStepOver = new QShortcut(QKeySequence(Qt::Key_F7), this);
    m_shortcutStepNext = new QShortcut(QKeySequence(Qt::Key_F8), this);
    m_shortcutStepOut = new QShortcut(QKeySequence(Qt::Key_F9), this);
    m_shortcutStepUntilRet = new QShortcut(QKeySequence(Qt::SHIFT | Qt::Key_F9), this);
    m_shortcutNavBack = new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Left), this);
    m_shortcutNavForward = new QShortcut(QKeySequence(Qt::ALT | Qt::Key_Right), this);

    connect(m_shortcutNavBack, &QShortcut::activated, this, [this]{ navDisasmBack(); });
    connect(m_shortcutNavForward, &QShortcut::activated, this, [this]{ navDisasmForward(); });
    m_shortcutDebug = new QShortcut(QKeySequence(Qt::Key_F10), this);
    m_shortcutFullscreen = new QShortcut(QKeySequence(Qt::Key_F11), this);
    m_shortcutAsm = new QShortcut(QKeySequence(Qt::Key_Pause), this);
    m_shortcutResend = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_X), this);
    m_shortcutClipboardListToL1 = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_L), this);

    m_shortcutFullscreen->setAutoRepeat(false);
    m_shortcutDebug->setAutoRepeat(false);
    m_shortcutAsm->setAutoRepeat(false);
    m_shortcutResend->setAutoRepeat(false);
    m_shortcutClipboardListToL1->setAutoRepeat(false);

    connect(m_shortcutFullscreen, &QShortcut::activated, [this]{ setFullscreen(m_fullscreen + 1); });
    connect(m_shortcutResend, &QShortcut::activated, this, &MainWindow::varResend);
    connect(m_shortcutClipboardListToL1, &QShortcut::activated, this, &MainWindow::varClipboardListToL1);
    connect(m_shortcutAsm, &QShortcut::activated, [this]{ sendEmuKey(CE_KEY_ASM); });
    connect(m_shortcutDebug, &QShortcut::activated, this, &MainWindow::debugToggle);
    connect(m_shortcutStepIn, &QShortcut::activated, this, &MainWindow::stepIn);
    connect(m_shortcutStepOver, &QShortcut::activated, this, &MainWindow::stepOver);
    connect(m_shortcutStepNext, &QShortcut::activated, this, &MainWindow::stepNext);
    connect(m_shortcutStepOut, &QShortcut::activated, this, &MainWindow::stepOut);
    connect(m_shortcutStepUntilRet, &QShortcut::activated, this, &MainWindow::stepUntilRet);

    m_ports->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_breakpoints->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    m_watchpoints->verticalHeader()->setSectionResizeMode(QHeaderView::Fixed);

    // Lua
    connect(ui->buttonRunLuaScript, &QPushButton::clicked, this, &MainWindow::runLuaScript);
    connect(ui->buttonLoadLuaScript, &QPushButton::clicked, this, [this] { loadLuaScript(); });
    connect(ui->buttonSaveLuaScript, &QPushButton::clicked, this, &MainWindow::saveLuaScript);
    connect(ui->resetREPLLuaState, &QPushButton::clicked, this, [this] { initLuaThings(luaState(true), true); });
    connect(ui->clearREPLConsole, &QPushButton::clicked, ui->REPLConsole, &QPlainTextEdit::clear);
    connect(&m_luaTimerPoll, &QTimer::timeout, this, &MainWindow::processLuaTimers);
    connect(ui->REPLInput, &QLineEdit::returnPressed, this, &MainWindow::LuaREPLeval);

    setCorner(Qt::BottomLeftCorner, Qt::LeftDockWidgetArea);
    setCorner(Qt::BottomRightCorner, Qt::RightDockWidgetArea);

    // configure table font
    QFont fixedFont = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    fixedFont.setStyleHint(QFont::Monospace);
    ui->breakpoints->setFont(fixedFont);
    ui->watchpoints->setFont(fixedFont);
    ui->ports->setFont(fixedFont);

    // absolute paths
    QString portableConfig = appDir().path() + SETTING_DEFAULT_CONFIG_FILE;
    QString sharedConfig = configPath + SETTING_DEFAULT_CONFIG_FILE;

    if (opts.settingsFile.isEmpty()) {
        if (fileExists(portableConfig)) {
            m_pathConfig = portableConfig;
            m_portable = true;
        } else {
            m_pathConfig = sharedConfig;
        }
    } else {
        m_pathConfig = QFileInfo(opts.settingsFile).absoluteFilePath();
    }

    if (opts.useSettings) {
        m_config = new QSettings(m_pathConfig, QSettings::IniFormat);
    } else {
        ui->checkPortable->blockSignals(true);
        ui->checkPortable->setEnabled(false);
        ui->checkPortable->blockSignals(false);
        m_config = new QSettings();
        m_config->clear();
    }

    QFileInfo configDir(QFileInfo(m_pathConfig).path());
    if (opts.useSettings && configDir.isDir() && !configDir.isWritable()) {
        m_pathConfig = portableConfig;
        ui->pathConfig->setText(portableConfig);
        m_portableActivated = true;
        m_portable = true;
    }

    QLocale prefLocale = m_config->value(
            SETTING_PREFERRED_LOCALE,
            QLocale{m_config->value(SETTING_PREFERRED_LANG).toString()}).toLocale();
    if (prefLocale != QLocale::C) {
        translateSwitch(prefLocale);
        ui->retranslateUi(this);
        translateExtras(TRANSLATE_INIT);
    }

    setupLuaUi();

    setAutoUpdates(m_config->value(SETTING_AUTOUPDATE, CEMU_RELEASE).toBool());
    setThemePreference(m_config->value(SETTING_UI_THEME, static_cast<int>(ThemePreference::System)).toInt());
    checkVersion();

#ifdef Q_OS_WIN
    installToggleConsole();
#endif

#ifdef Q_OS_MACOS
    ui->actionHideMenuBar->setVisible(false);
#endif

    iconsLoad();
    memLoadState();
    setFrameskip(m_config->value(SETTING_CAPTURE_FRAMESKIP, 1).toInt());
    setOptimizeRecord(m_config->value(SETTING_CAPTURE_OPTIMIZE, true).toBool());
    setStatusInterval(m_config->value(SETTING_STATUS_INTERVAL, 1).toInt());
    setLcdScale(m_config->value(SETTING_SCREEN_SCALE, 100).toInt());
    setLcdUpscale(m_config->value(SETTING_SCREEN_UPSCALE, LCDWidget::SharpBilinear).toInt());
    setLcdFullscreen(m_config->value(SETTING_SCREEN_FULLSCREEN, LCDWidget::PreserveAspectRatio).toInt());
    setSkinToggle(m_config->value(SETTING_SCREEN_SKIN, true).toBool());
    setLcdDma(m_config->value(SETTING_SCREEN_DMA, true).toBool());
    setLcdGamma(m_config->value(SETTING_SCREEN_GAMMA, true).toBool());
    setLcdResponse(m_config->value(SETTING_SCREEN_RESPONSE, true).toBool());
    setGuiSkip(m_config->value(SETTING_SCREEN_FRAMESKIP, 0).toInt());
    setKeypadGhosting(m_config->value(SETTING_KEYPAD_GHOSTING, true).toBool());
    setKeypadHolding(m_config->value(SETTING_KEYPAD_HOLDING, true).toBool());
    setKeypadMappingLabels(m_config->value(SETTING_KEYPAD_MAPPING_LABELS, false).toBool());
    setEmuSpeed(m_config->value(SETTING_EMUSPEED, 100).toInt());
    ui->checkSaveRestore->setChecked(m_config->value(SETTING_SAVE_ON_CLOSE, true).toBool());
    setFont(m_config->value(SETTING_DEBUGGER_TEXT_SIZE, 9).toInt());
    setDebugDisasmSpace(m_config->value(SETTING_DEBUGGER_DISASM_SPACE, false).toBool());
    setDebugDisasmTab(m_config->value(SETTING_DEBUGGER_DISASM_TAB, false).toBool());
    setDebugDisasmAddrCol(m_config->value(SETTING_DEBUGGER_ADDR_COL, true).toBool());
    setDebugDisasmDataCol(m_config->value(SETTING_DEBUGGER_DATA_COL, true).toBool());
    setDebugDisasmBoldSymbols(m_config->value(SETTING_DEBUGGER_BOLD_SYMBOLS, false).toBool());
    setDebugDisasmUppercase(m_config->value(SETTING_DEBUGGER_UPPERCASE, false).toBool());
    setDebugDisasmImplict(m_config->value(SETTING_DEBUGGER_IMPLICT, false).toBool());
    setDebugAutoSave(m_config->value(SETTING_DEBUGGER_RESTORE_ON_OPEN, false).toBool());
    setDebugAutoEquates(m_config->value(SETTING_DEBUGGER_AUTO_EQUATES, false).toBool());
    setDebugResetTrigger(m_config->value(SETTING_DEBUGGER_RESET_OPENS, false).toBool());
    setDebugIgnoreBreakpoints(m_config->value(SETTING_DEBUGGER_BREAK_IGNORE, false).toBool());
    setDebugSoftCommands(m_config->value(SETTING_DEBUGGER_ENABLE_SOFT, true).toBool());
    setAllowAnyRev(m_config->value(SETTING_DEBUGGER_ALLOW_ANY_REV, false).toBool());

    // disassembly goto history
    {
        const QStringList list = m_config->value(SETTING_DEBUGGER_DISASM_GOTO_HISTORY).toStringList();
        m_disasmGotoHistory.clear();
        m_disasmGotoHistory.reserve(list.size());
        for (const QString &s : list) {
            QString t = s.trimmed();
            if (!t.isEmpty()) {
                m_disasmGotoHistory.push_back(t);
                if (m_disasmGotoHistory.size() >= 50) { break; }
            }
        }
    }

    // memory editors goto history
    {
        const QStringList list = m_config->value(SETTING_DEBUGGER_MEM_GOTO_HISTORY).toStringList();
        m_memGotoHistory.clear();
        m_memGotoHistory.reserve(list.size());
        for (const QString &s : list) {
            QString t = s.trimmed();
            if (!t.isEmpty()) {
                m_memGotoHistory.push_back(t);
                if (m_memGotoHistory.size() >= 50) { break; }
            }
        }
    }

    setPythonEdition(qvariant_cast<Qt::CheckState>(m_config->value(SETTING_PYTHON_EDITION, Qt::PartiallyChecked)));
    setNormalOs(m_config->value(SETTING_DEBUGGER_NORM_OS, true).toBool());
    setDebugLcdDma(!m_config->value(SETTING_DEBUGGER_IGNORE_DMA, true).toBool());
    setFocusSetting(m_config->value(SETTING_PAUSE_FOCUS, false).toBool());
    setRecentSave(m_config->value(SETTING_RECENT_SAVE, true).toBool());
    setDockGroupDrag(m_config->value(SETTING_WINDOW_GROUP_DRAG, false).toBool());
    setMenuBarState(m_config->value(SETTING_WINDOW_MENUBAR, false).toBool());
    setStatusBarState(m_config->value(SETTING_WINDOW_STATUSBAR, false).toBool());
    setTop(m_config->value(SETTING_ALWAYS_ON_TOP, false).toBool());

    if (m_config->value(SETTING_NATIVE_CONSOLE, false).toBool()) {
        ui->radioConsole->setChecked(true);
        consoleModified();
    }

    // server name
    console(QStringLiteral("[CEmu] Initialized Server [") + opts.idString +
            QStringLiteral(" | ") + com.getServerName() + QStringLiteral("]\n"));

    m_dir.setPath(m_config->value(SETTING_CURRENT_DIR, appDir().path()).toString());

    m_pathArmRom = m_config->value(SETTING_ARM_ROM_PATH).toString();
    ui->pathArmRom->setText(m_pathArmRom);
    ui->buttonClearArmRom->setEnabled(!m_pathArmRom.isEmpty());

    if (!m_config->contains(SETTING_IMAGE_PATH) || m_portable) {
        QString path = QFileInfo(m_pathConfig).absolutePath() + SETTING_DEFAULT_IMAGE_FILE;
        if (m_portable) {
            path = appDir().relativeFilePath(path);
        }
        m_config->setValue(SETTING_IMAGE_PATH, QDir::cleanPath(path));
    }
    ui->pathImage->setText(m_config->value(SETTING_IMAGE_PATH).toString());

    m_pathImage = QDir::cleanPath(appDir().absoluteFilePath(ui->pathImage->text()));

    if (!m_config->contains(SETTING_DEBUGGER_IMAGE_PATH) || m_portable) {
        QString path = QFileInfo(m_pathConfig).absolutePath() + SETTING_DEFAULT_DEBUG_FILE;
        if (m_portable) {
            path = appDir().relativeFilePath(path);
        }
        m_config->setValue(SETTING_DEBUGGER_IMAGE_PATH, QDir::cleanPath(path));
    }
    ui->pathDebug->setText(m_config->value(SETTING_DEBUGGER_IMAGE_PATH).toString());

    keymapLoad();
    debugInit();
    debugBasicInit();

    optLoadFiles(opts, true);

    ui->pathRom->setText(m_portable ? appDir().relativeFilePath(m_pathRom) : m_pathRom);

    if (opts.useSettings) {
        ui->pathConfig->setText(m_pathConfig);
    }

    if (m_portable) {
        ui->checkPortable->blockSignals(true);
        ui->checkPortable->setChecked(true);
        ui->buttonChangeSavedDebugPath->setEnabled(false);
        ui->buttonChangeSavedImagePath->setEnabled(false);
        ui->checkPortable->blockSignals(false);
    }
}

void MainWindow::translateSwitch(const QLocale &locale) {
#ifdef LIBUSB_SUPPORT
    static const QHash<QLocale, quint16> langIdMap = {
        {QLocale::Afrikaans, 0x0436},
        {QLocale::Albanian, 0x041c},
        {{QLocale::Arabic, QLocale::SaudiArabia}, 0x0401},
        {{QLocale::Arabic, QLocale::Iraq}, 0x0801},
        {{QLocale::Arabic, QLocale::Egypt}, 0x0c01},
        {{QLocale::Arabic, QLocale::Libya}, 0x1001},
        {{QLocale::Arabic, QLocale::Algeria}, 0x1401},
        {{QLocale::Arabic, QLocale::Morocco}, 0x1801},
        {{QLocale::Arabic, QLocale::Tunisia}, 0x1c01},
        {{QLocale::Arabic, QLocale::Oman}, 0x2001},
        {{QLocale::Arabic, QLocale::Yemen}, 0x2401},
        {{QLocale::Arabic, QLocale::Syria}, 0x2801},
        {{QLocale::Arabic, QLocale::Jordan}, 0x2c01},
        {{QLocale::Arabic, QLocale::Lebanon}, 0x3001},
        {{QLocale::Arabic, QLocale::Kuwait}, 0x3401},
        {{QLocale::Arabic, QLocale::UnitedArabEmirates}, 0x3801},
        {{QLocale::Arabic, QLocale::Bahrain}, 0x3c01},
        {{QLocale::Arabic, QLocale::Qatar}, 0x4001},
        {QLocale::Armenian, 0x042b},
        {QLocale::Assamese, 0x044d},
        {{QLocale::Azerbaijani, QLocale::LatinScript, QLocale::Azerbaijan}, 0x042c},
        {{QLocale::Azerbaijani, QLocale::CyrillicScript, QLocale::Azerbaijan}, 0x082c},
        {QLocale::Basque, 0x042d},
        {QLocale::Belarusian, 0x0423},
        {QLocale::Bengali, 0x0445},
        {QLocale::Bulgarian, 0x0402},
        {QLocale::Burmese, 0x0455},
        {QLocale::Catalan, 0x0403},
        {{QLocale::Chinese, QLocale::Taiwan}, 0x0404},
        {{QLocale::Chinese, QLocale::China}, 0x0804},
        {{QLocale::Chinese, QLocale::HongKong}, 0x0c04},
        {{QLocale::Chinese, QLocale::Singapore}, 0x1004},
        {{QLocale::Chinese, QLocale::Macau}, 0x1404},
        {QLocale::Croatian, 0x041a},
        {QLocale::Czech, 0x0405},
        {QLocale::Danish, 0x0406},
        {{QLocale::Dutch, QLocale::Netherlands}, 0x0413},
        {{QLocale::Dutch, QLocale::Belgium}, 0x0813},
        {{QLocale::English, QLocale::UnitedStates}, 0x0409},
        {{QLocale::English, QLocale::UnitedKingdom}, 0x0809},
        {{QLocale::English, QLocale::Australia}, 0x0c09},
        {{QLocale::English, QLocale::Canada}, 0x1009},
        {{QLocale::English, QLocale::NewZealand}, 0x1409},
        {{QLocale::English, QLocale::Ireland}, 0x1809},
        {{QLocale::English, QLocale::SouthAfrica}, 0x1c09},
        {{QLocale::English, QLocale::Jamaica}, 0x2009},
        //{{QLocale::English, QLocale::Caribbean}, 0x2409},
        {{QLocale::English, QLocale::Belize}, 0x2809},
        {{QLocale::English, QLocale::TrinidadAndTobago}, 0x2c09},
        {{QLocale::English, QLocale::Zimbabwe}, 0x3009},
        {{QLocale::English, QLocale::Philippines}, 0x3409},
        {QLocale::Estonian, 0x0425},
        {QLocale::Faroese, 0x0438},
        {QLocale::Persian, 0x0429},
        {QLocale::Finnish, 0x040b},
        {QLocale::French, 0x040c},
        {{QLocale::French, QLocale::Belgium}, 0x080c},
        {{QLocale::French, QLocale::Canada}, 0x0c0c},
        {{QLocale::French, QLocale::Switzerland}, 0x100c},
        {{QLocale::French, QLocale::Luxembourg}, 0x140c},
        {{QLocale::French, QLocale::Monaco}, 0x180c},
        {QLocale::Georgian, 0x0437},
        {QLocale::German, 0x0407},
        {{QLocale::German, QLocale::Switzerland}, 0x0807},
        {{QLocale::German, QLocale::Austria}, 0x0c07},
        {{QLocale::German, QLocale::Luxembourg}, 0x1007},
        {{QLocale::German, QLocale::Liechtenstein}, 0x1407},
        {QLocale::Greek, 0x0408},
        {QLocale::Gujarati, 0x0447},
        {QLocale::Hebrew, 0x040d},
        {QLocale::Hindi, 0x0439},
        {QLocale::Hungarian, 0x040e},
        {QLocale::Icelandic, 0x040f},
        {QLocale::Indonesian, 0x0421},
        {QLocale::Italian, 0x0410},
        {{QLocale::Italian, QLocale::Switzerland}, 0x0810},
        {QLocale::Japanese, 0x0411},
        {QLocale::Kannada, 0x044b},
        {{QLocale::Kashmiri, QLocale::India}, 0x0860},
        {QLocale::Kazakh, 0x043f},
        {QLocale::Konkani, 0x0457},
        {QLocale::Korean, 0x0412},
        //{{QLocale::Korean, QLocale::Johab}, 0x0812},
        {QLocale::Latvian, 0x0426},
        {QLocale::Lithuanian, 0x0427},
        //{{QLocale::Lithuanian, QLocale::Classic}, 0x0827},
        {QLocale::Macedonian, 0x042f},
        {{QLocale::Malay, QLocale::Malaysia}, 0x043e},
        {{QLocale::Malay, QLocale::Brunei}, 0x083e},
        {QLocale::Malayalam, 0x044c},
        {QLocale::Manipuri, 0x0458},
        {QLocale::Marathi, 0x044e},
        {{QLocale::Nepali, QLocale::India}, 0x0861},
        {{QLocale::NorwegianBokmal}, 0x0414},
        {{QLocale::NorwegianNynorsk}, 0x0814},
        {QLocale::Oriya, 0x0448},
        {QLocale::Polish, 0x0415},
        {{QLocale::Portuguese, QLocale::Brazil}, 0x0416},
        {QLocale::Portuguese, 0x0816},
        {QLocale::Punjabi, 0x0446},
        {QLocale::Romanian, 0x0418},
        {QLocale::Russian, 0x0419},
        {QLocale::Sanskrit, 0x044f},
        {{QLocale::Serbian, QLocale::CyrillicScript, QLocale::Serbia}, 0x0c1a},
        {{QLocale::Serbian, QLocale::LatinScript, QLocale::Serbia}, 0x081a},
        {QLocale::Sindhi, 0x0459},
        {QLocale::Slovak, 0x041b},
        {QLocale::Slovenian, 0x0424},
        {QLocale::Spanish, 0x040a},
        {{QLocale::Spanish, QLocale::Mexico}, 0x080a},
        //{{QLocale::Spanish, QLocale::ModernSort}, 0x0c0a},
        {{QLocale::Spanish, QLocale::Guatemala}, 0x100a},
        {{QLocale::Spanish, QLocale::CostaRica}, 0x140a},
        {{QLocale::Spanish, QLocale::Panama}, 0x180a},
        {{QLocale::Spanish, QLocale::DominicanRepublic}, 0x1c0a},
        {{QLocale::Spanish, QLocale::Venezuela}, 0x200a},
        {{QLocale::Spanish, QLocale::Colombia}, 0x240a},
        {{QLocale::Spanish, QLocale::Peru}, 0x280a},
        {{QLocale::Spanish, QLocale::Argentina}, 0x2c0a},
        {{QLocale::Spanish, QLocale::Ecuador}, 0x300a},
        {{QLocale::Spanish, QLocale::Chile}, 0x340a},
        {{QLocale::Spanish, QLocale::Uruguay}, 0x380a},
        {{QLocale::Spanish, QLocale::Paraguay}, 0x3c0a},
        {{QLocale::Spanish, QLocale::Bolivia}, 0x400a},
        {{QLocale::Spanish, QLocale::ElSalvador}, 0x440a},
        {{QLocale::Spanish, QLocale::Honduras}, 0x480a},
        {{QLocale::Spanish, QLocale::Nicaragua}, 0x4c0a},
        {{QLocale::Spanish, QLocale::PuertoRico}, 0x500a},
        {QLocale::SouthernSotho, 0x0430},
        {{QLocale::Swahili, QLocale::Kenya}, 0x0441},
        {QLocale::Swedish, 0x041d},
        {{QLocale::Swedish, QLocale::Finland}, 0x081d},
        {QLocale::Tamil, 0x0449},
        //{{QLocale::Tatar, QLocale::Tatarstan}, 0x0444},
        {QLocale::Telugu, 0x044a},
        {QLocale::Thai, 0x041e},
        {QLocale::Turkish, 0x041f},
        {QLocale::Ukrainian, 0x0422},
        {{QLocale::Urdu, QLocale::Pakistan}, 0x0420},
        {{QLocale::Urdu, QLocale::India}, 0x0820},
        {{QLocale::Uzbek, QLocale::LatinScript, QLocale::Uzbekistan}, 0x0443},
        {{QLocale::Uzbek, QLocale::CyrillicScript, QLocale::Uzbekistan}, 0x0843},
        {QLocale::Vietnamese, 0x042a},
    };
    m_usbLangId = langIdMap.value(locale, langIdMap.value(locale.language(), 0x0409));
    libusb_setlocale(locale.name().toUtf8().constData());
#endif
    qApp->removeTranslator(&m_appTranslator);
    // For English, nothing to load after removing the translator.
    if (locale.language() == QLocale::English ||
        (m_appTranslator.load(locale, QStringLiteral(":/i18n/i18n/")) &&
         qApp->installTranslator(&m_appTranslator))) {
        m_config->remove(SETTING_PREFERRED_LANG);
        m_config->setValue(SETTING_PREFERRED_LOCALE, locale);
    } else {
        QMessageBox::warning(this, MSG_WARNING, tr("No translation available for this language :("));
    }
}

void MainWindow::translateExtras(int init) {
    QAction *action;

    TITLE_DOCKS = tr("Docks");
    TITLE_DEBUG = tr("Debug");
    MSG_INFORMATION = tr("Information");
    MSG_WARNING = tr("Warning");
    MSG_ERROR = tr("Error");
    MSG_ADD_MEMORY = tr("Add memory view");
    MSG_ADD_VISUALIZER = tr("Add memory visualizer");
    MSG_EDIT_UI = tr("Enable UI edit mode");
    ACTION_TOGGLE_BREAK = tr("Toggle Breakpoint");
    ACTION_TOGGLE_READ = tr("Toggle Read Watchpoint");
    ACTION_TOGGLE_WRITE = tr("Toggle Write Watchpoint");
    ACTION_TOGGLE_RW = tr("Toggle Read/Write Watchpoint");
    ACTION_GOTO_MEMORY_VIEW = tr("Goto Memory View");
    ACTION_GOTO_VAT_MEMORY_VIEW = tr("Goto VAT Memory View");
    ACTION_GOTO_DISASM_VIEW = tr("Goto Disasm View");
    ACTION_COPY_ADDR = tr("Copy Address");
    ACTION_COPY_DATA = tr("Copy Data");
    ACTION_RUN_UNTIL = tr("Run Until");

    QString __TXT_MEM_DOCK = tr("Memory View");
    QString __TXT_VISUALIZER_DOCK = tr("Memory Visualizer");
    QString __TXT_KEYHISTORY_DOCK = tr("Keypress History");

    QString __TXT_CLEAR_HISTORY = tr("Clear History");
    QString __TXT_SIZE = tr("Size");

    QString __TXT_GOTO = tr("Goto");
    QString __TXT_SEARCH = tr("Search");
    QString __TXT_SYNC = tr("Sync Changes");
    QString __TXT_ASCII = tr("Show ASCII");

    QString __TXT_CONSOLE = tr("Console");
    QString __TXT_SETTINGS = tr("Settings");
    QString __TXT_VARIABLES = tr("Variables");
    QString __TXT_CAPTURE = tr("Capture");
    QString __TXT_STATE = tr("State");
    QString __TXT_KEYPAD = tr("Keypad");

    QString __TXT_TI_BASIC_DEBUG = tr("TI-Basic Debug");
    QString __TXT_DEBUG_CONTROL = tr("Debug Control");
    QString __TXT_CPU_STATUS = tr("CPU Status");
    QString __TXT_DISASSEMBLY = tr("Disassembly");
    QString __TXT_MEMORY = tr("Memory");
    QString __TXT_TIMERS = tr("Timers");
    QString __TXT_BREAKPOINTS = tr("Breakpoints");
    QString __TXT_WATCHPOINTS = tr("Watchpoints");
    QString __TXT_PORTMON = tr("Port Monitor");
    QString __TXT_OS_VIEW = tr("OS Variables");
    QString __TXT_OS_STACKS = tr("OS Stacks");
    QString __TXT_MISC = tr("Miscellaneous");
    QString __TXT_AUTOTESTER = tr("AutoTester");
    QString __TXT_SCRIPTING = tr("Scripting");

    setWindowTitle(QStringLiteral("CEmu | ") + opts.idString);

    if (init == TRANSLATE_UPDATE) {
        for (const auto &dock : findChildren<DockWidget*>()) {
            if (dock->windowTitle() == TXT_MEM_DOCK) {
                QList<QPushButton*> buttons = dock->findChildren<QPushButton*>();
                QList<QToolButton*> tools = dock->findChildren<QToolButton*>();
                dock->setWindowTitle(__TXT_MEM_DOCK);
                buttons.at(0)->setText(__TXT_GOTO);
                buttons.at(1)->setText(__TXT_SEARCH);
                tools.at(0)->setToolTip(__TXT_ASCII);
                tools.at(1)->setToolTip(__TXT_SYNC);
            }
            if (dock->windowTitle() == TXT_VISUALIZER_DOCK) {
                dock->setWindowTitle(__TXT_VISUALIZER_DOCK);
                static_cast<VisualizerWidget*>(dock->widget())->translate();
            }
            if (dock->windowTitle() == TXT_KEYHISTORY_DOCK) {
                QList<QPushButton*> buttons = dock->findChildren<QPushButton*>();
                QList<QLabel*> labels = dock->findChildren<QLabel*>();
                dock->setWindowTitle(__TXT_KEYHISTORY_DOCK);
                buttons.at(0)->setText(__TXT_CLEAR_HISTORY);
                labels.at(0)->setText(__TXT_SIZE);
            }
            if (dock->windowTitle() == TXT_CONSOLE) {
                dock->setWindowTitle(__TXT_CONSOLE);
            }
            if (dock->windowTitle() == TXT_SETTINGS) {
                dock->setWindowTitle(__TXT_SETTINGS);
            }
            if (dock->windowTitle() == TXT_VARIABLES) {
                dock->setWindowTitle(__TXT_VARIABLES);
            }
            if (dock->windowTitle() == TXT_CAPTURE) {
                dock->setWindowTitle(__TXT_CAPTURE);
            }
            if (dock->windowTitle() == TXT_STATE) {
                dock->setWindowTitle(__TXT_STATE);
            }
            if (dock->windowTitle() == TXT_KEYPAD) {
                dock->setWindowTitle(__TXT_KEYPAD);
            }
            if (dock->windowTitle() == TXT_TI_BASIC_DEBUG) {
                dock->setWindowTitle(__TXT_TI_BASIC_DEBUG);
            }
            if (dock->windowTitle() == TXT_DEBUG_CONTROL) {
                dock->setWindowTitle(__TXT_DEBUG_CONTROL);
            }
            if (dock->windowTitle() == TXT_CPU_STATUS) {
                dock->setWindowTitle(__TXT_CPU_STATUS);
            }
            if (dock->windowTitle() == TXT_DISASSEMBLY) {
                dock->setWindowTitle(__TXT_DISASSEMBLY);
            }
            if (dock->windowTitle() == TXT_MEMORY) {
                dock->setWindowTitle(__TXT_MEMORY);
            }
            if (dock->windowTitle() == TXT_TIMERS) {
                dock->setWindowTitle(__TXT_TIMERS);
            }
            if (dock->windowTitle() == TXT_BREAKPOINTS) {
                dock->setWindowTitle(__TXT_BREAKPOINTS);
            }
            if (dock->windowTitle() == TXT_WATCHPOINTS) {
                dock->setWindowTitle(__TXT_WATCHPOINTS);
            }
            if (dock->windowTitle() == TXT_PORTMON) {
                dock->setWindowTitle(__TXT_PORTMON);
            }
            if (dock->windowTitle() == TXT_OS_VIEW) {
                dock->setWindowTitle(__TXT_OS_VIEW);
            }
            if (dock->windowTitle() == TXT_OS_STACKS) {
                dock->setWindowTitle(__TXT_OS_STACKS);
            }
            if (dock->windowTitle() == TXT_MISC) {
                dock->setWindowTitle(__TXT_MISC);
            }
            if (dock->windowTitle() == TXT_AUTOTESTER) {
                dock->setWindowTitle(__TXT_AUTOTESTER);
            }
            if (dock->windowTitle() == TXT_SCRIPTING) {
                dock->setWindowTitle(__TXT_SCRIPTING);
            }
            if (dock->objectName() == QStringLiteral("debugLcdWidget_dock")) {
                dock->setWindowTitle(tr("LCD Controller & Driver"));
            }
        }

        m_varTableModel->retranslate();
    }
    varUpdate();

    TXT_MEM_DOCK = __TXT_MEM_DOCK;
    TXT_VISUALIZER_DOCK = __TXT_VISUALIZER_DOCK;
    TXT_KEYHISTORY_DOCK = __TXT_KEYHISTORY_DOCK;

    TXT_CLEAR_HISTORY = __TXT_CLEAR_HISTORY;
    TXT_SIZE = __TXT_SIZE;

    TXT_CONSOLE = __TXT_CONSOLE;
    TXT_SETTINGS = __TXT_SETTINGS;
    TXT_VARIABLES = __TXT_VARIABLES;
    TXT_CAPTURE = __TXT_CAPTURE;
    TXT_STATE = __TXT_STATE;
    TXT_KEYPAD = __TXT_KEYPAD;

    TXT_TI_BASIC_DEBUG = __TXT_TI_BASIC_DEBUG;
    TXT_DEBUG_CONTROL = __TXT_DEBUG_CONTROL;
    TXT_CPU_STATUS = __TXT_CPU_STATUS;
    TXT_DISASSEMBLY = __TXT_DISASSEMBLY;
    TXT_MEMORY = __TXT_MEMORY;
    TXT_TIMERS = __TXT_TIMERS;
    TXT_BREAKPOINTS = __TXT_BREAKPOINTS;
    TXT_WATCHPOINTS = __TXT_WATCHPOINTS;
    TXT_PORTMON = __TXT_PORTMON;
    TXT_OS_VIEW = __TXT_OS_VIEW;
    TXT_OS_STACKS = __TXT_OS_STACKS;
    TXT_MISC = __TXT_MISC;
    TXT_AUTOTESTER = __TXT_AUTOTESTER;
    TXT_SCRIPTING = __TXT_SCRIPTING;

#ifdef _WIN32
    TXT_TOGGLE_CONSOLE = tr("Toggle Windows Console");
#endif

    if (init == TRANSLATE_UPDATE) {
        m_actionToggleUI->setText(MSG_EDIT_UI);
        m_actionAddMemory->setText(MSG_ADD_MEMORY);
        m_actionAddVisualizer->setText(MSG_ADD_VISUALIZER);
        if (m_actionEz80GdbServer) {
            m_actionEz80GdbServer->setText(tr("eZ80 GDB Server..."));
            m_actionEz80GdbServer->setStatusTip(tr("Configure the local eZ80 GDB port and view the connection command."));
        }
#ifdef COPROC_DEBUG_SUPPORT
        if (m_actionArmDebugger) m_actionArmDebugger->setText(tr("ARM Coprocessor Debugger..."));
        if (m_actionArmGdbServer) {
            m_actionArmGdbServer->setText(tr("ARM GDB Server..."));
            m_actionArmGdbServer->setStatusTip(tr("Configure the local ARM GDB port and view the connection command."));
        }
#endif
        m_menuDebug->setTitle(TITLE_DEBUG);
        m_menuDocks->setTitle(TITLE_DOCKS);

        action = m_menuDocks->actions().at(0);
        action->setText(TXT_VARIABLES);
        action = m_menuDocks->actions().at(1);
        action->setText(TXT_CAPTURE);
        action = m_menuDocks->actions().at(2);
        action->setText(TXT_SETTINGS);
        action = m_menuDocks->actions().at(3);
        action->setText(TXT_CONSOLE);
        action = m_menuDocks->actions().at(4);
        action->setText(TXT_STATE);
        action = m_menuDocks->actions().at(5);
        action->setText(TXT_KEYPAD);
        action = m_menuDocks->actions().at(6);
        action->setText(TXT_SCRIPTING);

        action = m_menuDebug->actions().at(0);
        action->setText(TXT_TI_BASIC_DEBUG);
        action = m_menuDebug->actions().at(1);
        action->setText(TXT_DEBUG_CONTROL);
        action = m_menuDebug->actions().at(2);
        action->setText(TXT_CPU_STATUS);
        action = m_menuDebug->actions().at(3);
        action->setText(TXT_DISASSEMBLY);
        action = m_menuDebug->actions().at(4);
        action->setText(TXT_MEMORY);
        action = m_menuDebug->actions().at(5);
        action->setText(TXT_TIMERS);
        action = m_menuDebug->actions().at(6);
        action->setText(TXT_BREAKPOINTS);
        action = m_menuDebug->actions().at(7);
        action->setText(TXT_WATCHPOINTS);
        action = m_menuDebug->actions().at(8);
        action->setText(TXT_PORTMON);
        action = m_menuDebug->actions().at(9);
        action->setText(TXT_OS_VIEW);
        action = m_menuDebug->actions().at(10);
        action->setText(TXT_OS_STACKS);
        action = m_menuDebug->actions().at(11);
        action->setText(TXT_MISC);
        action = m_menuDebug->actions().at(12);
        action->setText(TXT_AUTOTESTER);

#ifdef _WIN32
        actionToggleConsole->setText(TXT_TOGGLE_CONSOLE);
#endif
    }
}

void MainWindow::applyThemeFromPreference() {
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
    Qt::ColorScheme scheme = Qt::ColorScheme::Unknown;
    bool explicitScheme = false;
    switch (m_themePreference) {
    case ThemePreference::System:
        scheme = Qt::ColorScheme::Unknown;
        break;
    case ThemePreference::Light:
        scheme = Qt::ColorScheme::Light;
        explicitScheme = true;
        break;
    case ThemePreference::Dark:
        scheme = Qt::ColorScheme::Dark;
        explicitScheme = true;
        break;
    }
    qApp->styleHints()->setColorScheme(scheme);

#if defined(Q_OS_WIN)
    if (explicitScheme) {
        if (QStyle *fusion = QStyleFactory::create("Fusion"_L1)) {
            QApplication::setStyle(fusion);
        }
    } else {
        const auto available = QStyleFactory::keys();
        if (available.contains("WindowsVista"_L1, Qt::CaseInsensitive)) {
            if (QStyle *vista = QStyleFactory::create("WindowsVista"_L1)) {
                QApplication::setStyle(vista);
            }
        }
    }
#elif defined(Q_OS_MACOS)
    Q_UNUSED(explicitScheme);
#else
    if (explicitScheme) {
        if (QStyle *fusion = QStyleFactory::create("Fusion"_L1)) {
            QApplication::setStyle(fusion);
        }
    }
#endif

#else
    // Older Qt versions can report the system theme but cannot override it.
    ui->comboTheme->setEnabled(false);
#endif
    darkModeSwitch(isSystemInDarkMode());
}

void MainWindow::darkModeSwitch(bool darkMode) {
    m_isInDarkMode = darkMode;
    if (darkMode) {
        m_cBack.setColor(QPalette::Base, QColor(Qt::blue).lighter(180));
        m_cBack.setColor(QPalette::Text, Qt::black);
    } else {
        m_cBack.setColor(QPalette::Base, QColor(Qt::yellow).lighter(160));
        m_cBack.setColor(QPalette::Text, Qt::black);
    }
    ui->disasm->updateDarkMode();
    debugBasicUpdateDarkMode();
    ui->luaScriptEditor->updateDarkMode();
}

void MainWindow::changeEvent(QEvent* event) {
    const auto eventType = event->type();
    if (eventType == QEvent::LanguageChange) {
        if (m_setup) {
            ui->retranslateUi(this);
            translateExtras(TRANSLATE_UPDATE);
        }
    } else if (eventType == QEvent::LocaleChange) {
        translateSwitch(QLocale::system());
    }
    QMainWindow::changeEvent(event);
    if (eventType == QEvent::ThemeChange ||
        eventType == QEvent::ApplicationPaletteChange ||
        eventType == QEvent::PaletteChange) {
        darkModeSwitch(isSystemInDarkMode());
    }
}

void MainWindow::setThemePreference(int index) {
    const auto pref = static_cast<ThemePreference>(index);

    if (ui && ui->comboTheme && ui->comboTheme->currentIndex() != index) {
        QSignalBlocker blocker(ui->comboTheme);
        ui->comboTheme->setCurrentIndex(index);
    }

    m_themePreference = pref;

    if (m_config && opts.useSettings) {
        m_config->setValue(SETTING_UI_THEME, index);
    }

    applyThemeFromPreference();
}

void MainWindow::showEvent(QShowEvent *e) {
    if (!m_setup) {
        e->ignore();
        return;
    }
    QMainWindow::showEvent(e);
    e->accept();
}

DockWidget *MainWindow::redistributeFindDock(const QPoint &pos) const {
    QWidget *child = childAt(pos);
    if (QTabBar *tabBar = findSelfOrParent<QTabBar *>(child)) {
        child = childAt(QPoint({pos.x(), tabBar->mapTo(this, QPoint{}).y() - 1}));
    }
    return findSelfOrParent<DockWidget *>(child);
}

bool MainWindow::redistributeDocks(
        [[maybe_unused]] const QPoint &pos,
        [[maybe_unused]] const QPoint &offset,
        [[maybe_unused]] Qt::CursorShape cursorShape,
        [[maybe_unused]] int (QSize::*dimension)() const,
        [[maybe_unused]] Qt::Orientation orientation) {
    if (cursor().shape() == cursorShape) {
        if (DockWidget *before = redistributeFindDock(pos - offset)) {
            if (DockWidget *after = redistributeFindDock(pos + offset)) {
                if (before != after) {
                    int size = (before->size().*dimension)() + (after->size().*dimension)();
                    resizeDocks({before, after}, {size / 2, size - size / 2}, orientation);
                    return true;
                }
            }
        }
    }
    return false;
}

void MainWindow::raiseContainingDock(QWidget *widget) const {
    QWidget *dock = findSelfOrParent<QDockWidget*>(widget);
    if (dock != Q_NULLPTR) {
        if (m_uiEditMode) {
            dock->show();
        }
        dock->activateWindow();
        dock->raise();
    }
}

void MainWindow::mouseDoubleClickEvent(QMouseEvent *event) {
    if (!childAt(event->pos())) {
        int sep = style()->pixelMetric(QStyle::PM_DockWidgetSeparatorExtent, Q_NULLPTR, this);
        if (redistributeDocks(event->pos(), {sep, 0}, Qt::SplitHCursor, &QSize::width, Qt::Horizontal) ||
            redistributeDocks(event->pos(), {0, sep}, Qt::SplitVCursor, &QSize::height, Qt::Vertical)) {
            event->accept();
            return;
        }
    }
    QMainWindow::mouseDoubleClickEvent(event);
}


void MainWindow::semiExclusiveButtonPressed() const {
    auto button = static_cast<QAbstractButton *>(sender());
    auto group = button->group();
    group->setExclusive(group->checkedButton() != button);
}

void MainWindow::setup() {
    if (!m_initPassed) {
        QFile(m_pathConfig).remove();
        close();
        return;
    }

    m_uiEditMode = m_config->value(SETTING_UI_EDIT_MODE, true).toBool();


    setUIDocks();
    m_menuDebug->addSeparator();
    m_actionEz80GdbServer = m_menuDebug->addAction(tr("eZ80 GDB Server..."));
    connect(m_actionEz80GdbServer, &QAction::triggered, this, [this] { showGdbServerSettings(this, GdbTarget::Ez80); });

    const auto startupPort = [this](const GdbPort &server, quint16 cliPort) {
        if (cliPort || !opts.useSettings) return cliPort;
        return m_config->value(server.setting).toString().toUShort();
    };
    m_ez80GdbPort.configured = startupPort(m_ez80GdbPort, opts.ez80GdbPort);
#ifdef COPROC_DEBUG_SUPPORT
    m_actionArmDebugger = new QAction(QIcon(QStringLiteral(":/icons/resources/icons/debugger.png")),
                                      tr("ARM Coprocessor Debugger..."), this);
    connect(m_actionArmDebugger, &QAction::triggered, this, &MainWindow::showArmDebugger);
    m_menuDebug->addAction(m_actionArmDebugger);
    m_actionArmGdbServer = m_menuDebug->addAction(tr("ARM GDB Server..."));
    connect(m_actionArmGdbServer, &QAction::triggered, this, [this] { showGdbServerSettings(this, GdbTarget::Arm); });

    m_armGdbPort.configured = startupPort(m_armGdbPort, opts.armGdbPort);
    if (m_armGdbPort.configured && m_armGdbPort.configured == m_ez80GdbPort.configured) {
        // An explicit CLI port wins over a saved port for the other CPU.
        auto &conflict = opts.ez80GdbPort ? m_armGdbPort : m_ez80GdbPort;
        console(QStringLiteral("[CEmu] Ignoring %1=%2 for this session. The GDB servers require different ports.\n")
                    .arg(conflict.setting).arg(conflict.configured), EmuThread::ConsoleErr);
        conflict.configured = 0;
    }
#endif
    show();

    if (m_ez80GdbPort.configured) startEz80GdbServer(m_ez80GdbPort.configured);
#ifdef COPROC_DEBUG_SUPPORT
    if (m_armGdbPort.configured) ensureArmGdbServer();
#endif

    const QByteArray geometry = m_config->value(SETTING_WINDOW_GEOMETRY, QByteArray()).toByteArray();
    if (restoreState(m_config->value(SETTING_WINDOW_STATE).toByteArray()) && restoreGeometry(geometry) && restoreGeometry(geometry)) {
        const QPoint position = m_config->value(SETTING_WINDOW_POSITION).toPoint();
        QTimer::singleShot(0, [this, position]() { move(position); });
    } else {
        foreach (DockWidget *dw, m_dockPtrs) {
            dw->setVisible(true);
        }
        resize(minimumWidth(), minimumHeight());
        setGeometry(QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter, size(), qApp->screens().first()->availableGeometry()));
    }

    // restore the fullscreen modes as needed
    if (opts.fullscreen == -1) {
        setFullscreen(m_config->value(SETTING_WINDOW_FULLSCREEN, 0).toInt());
    } else {
        setFullscreen(opts.fullscreen);
    }

    setUIEditMode(m_uiEditMode);

    stateLoadInfo();
    recentLoadInfo();

    if (m_config->value(SETTING_DEBUGGER_RESTORE_ON_OPEN).toBool()) {
        if (!opts.debugFile.isEmpty()) {
            debugImportFile(opts.debugFile);
        } else {
            debugImportFile(m_config->value(SETTING_DEBUGGER_IMAGE_PATH).toString());
        }
    }

    if (opts.useSettings && isFirstRun() && m_initPassed && !m_needFullReset) {
        QMessageBox *info = new QMessageBox();
        m_config->setValue(SETTING_FIRST_RUN, true);
        info->setWindowTitle(MSG_INFORMATION);
        info->setText(tr("Welcome!\n\nCEmu uses a customizable dock-style interface. "
                            "Drag and drop to move tabs and windows around on the screen, "
                            "and choose which docks are available in the 'Docks' menu in the topmost bar. "
                            "Be sure that 'Enable UI edit mode' is selected when laying out your interface. "
                            "Enjoy!"
                             "\n\n(Notice: depending on your version, you can drag grouped tabs or an individual tab from their title or tab bar, respectively)"
                         ));
        info->setWindowModality(Qt::NonModal);
        info->setWindowFlags(info->windowFlags() | Qt::WindowStaysOnTopHint);
        info->setAttribute(Qt::WA_DeleteOnClose);
        info->show();
    }

    translateExtras(TRANSLATE_UPDATE);

    optUsb(opts);
    optSend(opts, true);
    if (opts.speed != -1) {
        setEmuSpeed(opts.speed);
    }

    if (m_portableActivated) {
        QMessageBox *info = new QMessageBox();
        info->setWindowTitle(MSG_INFORMATION);
        info->setText(tr("CEmu was not able to write to the standard settings location.\n"
                         "Portable mode has been activated."));
        info->setWindowModality(Qt::NonModal);
        info->setWindowFlags(info->windowFlags() | Qt::WindowStaysOnTopHint);
        info->setAttribute(Qt::WA_DeleteOnClose);
        info->show();
    }

    setUIDockEditMode(m_uiEditMode);
    ui->lcd->setFocus();
    m_setup = true;
}

bool MainWindow::startEz80GdbServer(quint16 port) {
    const quint16 boundPort = gdbstub_listen(port);
    if (!boundPort) {
        console(QStringLiteral("[CEmu] Could not start eZ80 GDB server on 127.0.0.1:%1\n").arg(port),
                EmuThread::ConsoleErr);
        return false;
    }
    m_ez80GdbPort.listening = boundPort;
    console(QStringLiteral("[CEmu] eZ80 GDB server listening on 127.0.0.1:%1\n").arg(boundPort));
    return true;
}

#ifdef COPROC_DEBUG_SUPPORT
bool MainWindow::ensureArmGdbServer() {
    return m_armGdbPort.listening || startArmGdbServer(m_armGdbPort.configured);
}

bool MainWindow::startArmGdbServer(quint16 port) {
    // Bind first so an unavailable port leaves the current listener usable.
    auto server = std::make_unique<ArmGdbServer>(
        [this](const QString &message, bool error) {
            console(QStringLiteral("[CEmu] %1\n").arg(message),
                    error ? EmuThread::ConsoleErr : EmuThread::ConsoleNorm);
        }, this);
    if (!server->start(port)) return false;
    delete m_armGdbServer;
    m_armGdbServer = server.release();
    m_armGdbPort.listening = m_armGdbServer->port();
    return true;
}
#endif

void MainWindow::showGdbServerSettings(QWidget *parent, GdbTarget target) {
    const bool arm = target == GdbTarget::Arm;
    auto &server = arm ? m_armGdbPort : m_ez80GdbPort;
    QDialog dialog(parent);
    dialog.setMinimumSize(434, 250);
    dialog.setWindowTitle(arm ? tr("ARM GDB Server") : tr("eZ80 GDB Server"));
    auto *layout = new QFormLayout(&dialog);
    QSpinBox port;
    port.setRange(0, 65535);
    port.setSpecialValueText(tr("Automatic"));
    port.setValue(server.configured);
    layout->addRow(tr("Local TCP port"), &port);

    const QString persistence = opts.useSettings ? tr("A saved fixed port starts when CEmu launches.")
                                                 : tr("Changes apply to this session.");
    QLabel help(tr("Apply to start the server for external GDB. Automatic chooses a free local port.")
                + QLatin1Char(' ') + persistence);
    help.setWordWrap(true);
    layout->addRow(&help);
    QLabel endpoint;
    endpoint.setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    layout->addRow(&endpoint);
    QLabel feedback;
    feedback.setWordWrap(true);
    layout->addRow(&feedback);

    const auto updateEndpoint = [&] {
        endpoint.setText(server.listening ? QStringLiteral("target remote 127.0.0.1:%1").arg(server.listening)
                                          : tr("Server is idle."));
    };
    updateEndpoint();
    QDialogButtonBox buttons(QDialogButtonBox::Apply | QDialogButtonBox::Close);
    layout->addRow(&buttons);
    connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(&port, &QSpinBox::valueChanged, &feedback, &QLabel::clear);
    connect(buttons.button(QDialogButtonBox::Apply), &QPushButton::clicked, &dialog, [&] {
        const auto requestedPort = static_cast<quint16>(port.value());
#ifdef COPROC_DEBUG_SUPPORT
        const auto &other = arm ? m_ez80GdbPort : m_armGdbPort;
        if (requestedPort && (requestedPort == other.configured || requestedPort == other.listening ||
                              (opts.useSettings && requestedPort == m_config->value(other.setting).toUInt()))) {
            feedback.setText(tr("The eZ80 and ARM GDB servers require different ports."));
            return;
        }
#endif
        if (!server.listening || (requestedPort != server.listening && requestedPort != server.configured)) {
            bool started;
#ifdef COPROC_DEBUG_SUPPORT
            if (arm) {
                if (server.listening && (m_armGdbServer->hasClient() ||
                                         (m_armDebugger && m_armDebugger->isConnectedToServer(server.listening)))) {
                    feedback.setText(tr("Detach GDB or close the ARM debugger before changing the port."));
                    return;
                }
                started = startArmGdbServer(requestedPort);
            } else
#endif
            {
                if (gdbstub_is_connected()) {
                    feedback.setText(tr("Detach GDB before changing the port."));
                    return;
                }
                started = startEz80GdbServer(requestedPort);
            }
            if (!started) {
                feedback.setText(tr("Could not start the server on this port. See the CEmu console for details."));
                return;
            }
        }
        server.configured = requestedPort;
        if (opts.useSettings) m_config->setValue(server.setting, requestedPort);
        updateEndpoint();
        feedback.setText(opts.useSettings ? tr("Port saved.") : tr("Port applied for this session."));
    });
    dialog.exec();
}

#ifdef COPROC_DEBUG_SUPPORT
void MainWindow::showArmDebugger() {
    if (!ensureArmGdbServer()) {
        QMessageBox::warning(this, MSG_ERROR,
                             tr("Could not start the ARM GDB server. Check Debug > ARM GDB Server for the port setting."));
        return;
    }
    if (!m_armDebugger) {
        m_armDebugger = new ArmDebugger(this);
        connect(m_armDebugger, &ArmDebugger::configureServerRequested, this,
                [this] { showGdbServerSettings(m_armDebugger, GdbTarget::Arm); });
        connect(m_armDebugger, &ArmDebugger::reconnectRequested, this, &MainWindow::showArmDebugger);
    }
    if (!m_armDebugger->isConnectedToServer(m_armGdbServer->port())) {
        if (m_armGdbServer->hasClient()) {
            QMessageBox::information(this, tr("ARM GDB server in use"),
                                     tr("The ARM GDB server already has a client connected."));
            return;
        }
        m_armDebugger->connectToServer(m_armGdbServer->port());
    }
    m_armDebugger->show();
    m_armDebugger->raise();
    m_armDebugger->activateWindow();
}
#endif

void MainWindow::sendEmuKey(uint16_t key) {
    emu.enqueueKeys(key);
}

void MainWindow::sendEmuLetterKey(char letter) {
    if (letter >= '0' && letter <= '9') {
        sendEmuKey(0x8E + letter - '0');
    } else if (letter >= 'A' && letter <= 'Z') {
        sendEmuKey(0x9A + letter - 'A');
    } else if (letter == 'Z' + 1 || letter == '@') { /* [ or @ for theta (caller should replace it) */
        sendEmuKey(0xCC);
    }
}

void MainWindow::sendEmuKeySequence(const QString &sequence) {
    autotester::key_sequence_handlers_t handlers;
    handlers.keyEvent = [](uint8_t row, uint8_t col, bool pressed) {
        emu_keypad_event(row, col, pressed);
    };
    handlers.delay = [](unsigned int ms) {
        guiDelay(static_cast<int>(ms));
    };
    handlers.error = [](const std::string& error) {
        std::cerr << "[CEmu] " << error << std::endl;
    };

    autotester::runKeySequence(sequence.toStdString(), handlers);
}

void MainWindow::optSend(CEmuOpts &o, bool initialStartup) {
    int speed = m_config->value(SETTING_EMUSPEED).toInt();
    if (!o.autotesterFile.isEmpty()) {
        if (!autotesterOpen(o.autotesterFile)) {
           if (!o.deforceReset) {
               resetEmu();
           }
           setEmuSpeed(100);

           // Race condition requires this
           guiDelay(o.deforceReset ? 100 : 4000);
           autotesterLaunch();
        }
    }

    if (!o.sendFiles.isEmpty() || !o.sendArchFiles.isEmpty() || !o.sendRAMFiles.isEmpty()) {
        if (!o.deforceReset) {
            resetEmu();
        }
        setEmuSpeed(100);

        // Race condition requires this
        guiDelay(o.deforceReset ? 100 : 4000);
        if (!o.sendFiles.isEmpty()) {
            sendingHandler->sendFiles(o.sendFiles, LINK_FILE);
        }
        if (!o.sendArchFiles.isEmpty()) {
            sendingHandler->sendFiles(o.sendArchFiles, LINK_ARCH);
        }
        if (!o.sendRAMFiles.isEmpty()) {
            sendingHandler->sendFiles(o.sendRAMFiles, LINK_RAM);
        }
    }

    if (!o.luaScripts.isEmpty() || (initialStartup && !m_luaAutoloadRan && hasLuaAutoloadScripts())) {
        runLuaStartupScripts(o.luaScripts);
    }

    setThrottle(o.useUnthrottled ? Qt::Unchecked : Qt::Checked);
    setEmuSpeed(speed);

    if (!o.launchPrgm.isEmpty()) {
        guiDelay(50);
        sendEmuKey(CE_KEY_CLEAR);
        sendEmuKey(CE_KEY_PRGM);
        for (const QChar &c : o.launchPrgm) {
            sendEmuLetterKey(c.toLatin1());
        }
        sendEmuKey(CE_KEY_ENTER);
    }

    if (!o.keySequence.isEmpty()) {
        sendEmuKeySequence(o.keySequence);
    }
}

void MainWindow::optUsb(CEmuOpts &o) {
    if (o.usbDevice.isEmpty()) {
        return;
    }
    if (!o.usbDevice.compare(QStringLiteral("disconnect"), Qt::CaseInsensitive)) {
        emu.usbPlugDevice();
        return;
    }
    emu.usbPlugDevice({
            QStringLiteral("physical"),
            o.usbDevice,
        }, &MainWindow::usbUnplugCallback, this);
}

void MainWindow::optLoadFiles(const CEmuOpts &o, bool initialStartup) {
    if (o.romFile.isEmpty()) {
        const QString path = m_config->value(SETTING_ROM_PATH, QString()).toString();
        if (path.isEmpty()) {
            m_pathRom.clear();
        } else {
            m_pathRom = QDir::cleanPath(appDir().absoluteFilePath(path));
        }
    } else {
        m_pathRom = QDir::cleanPath(o.romFile);
        if (!m_config->contains(SETTING_ROM_PATH)) {
            m_config->setValue(SETTING_ROM_PATH, m_pathRom);
        }
    }

    if (!fileExists(m_pathRom)) {
        if (!runSetup()) {
            if (initialStartup) {
                m_initPassed = false;
            } else {
                close();
            }
        }
        return;
    }

    // Import an explicit image once, keeping the configured autosave destination.
    const bool restore = o.restoreOnOpen && !o.forceReloadRom;
    const bool imageFound = fileExists(o.imageFile);
    if (restore && !o.imageFile.isEmpty() && !imageFound) {
        console(QStringLiteral("[CEmu] Could not open the requested image: %1\n").arg(o.imageFile), EmuThread::ConsoleErr);
    }
    if (restore && imageFound) {
        stateFromPath(o.imageFile);
    } else if (initialStartup) {
        const bool autoRestore = restore && o.useSettings && m_config->value(SETTING_RESTORE_ON_OPEN, true).toBool();
        emuLoad(autoRestore ? EMU_DATA_IMAGE : EMU_DATA_ROM);
    } else if (o.forceReloadRom) {
        emuLoad(EMU_DATA_ROM);
        guiDelay(500);
    }
}

MainWindow::~MainWindow() {
    if (m_ez80GdbPort.listening) gdbstub_shutdown();
#ifdef COPROC_DEBUG_SUPPORT
    delete m_armDebugger;
    m_armDebugger = nullptr;
    delete m_armGdbServer;
    m_armGdbServer = nullptr;
#endif
    if (m_edLuaInitialized && ed_lua) runLuaCleanup(*ed_lua, "shutdown");
    if (m_replLuaInitialized && repl_lua) runLuaCleanup(*repl_lua, "shutdown");
    if (m_watchpoints) {
        for (int row = 0; row < m_watchpoints->rowCount(); ++row) {
            watchReleaseCount(row);
        }
    }
#ifdef LIBUSB_SUPPORT
    if (m_usbContext) {
        if (m_usbHotplugCallbackHandle) {
            if (m_usbEventThread) {
                m_usbEventThread->requestInterruption();
            }
            libusb_hotplug_deregister_callback(m_usbContext, m_usbHotplugCallbackHandle);
            m_usbHotplugCallbackHandle = {};
            if (m_usbEventThread) {
                m_usbEventThread->wait();
                m_usbEventThread = nullptr;
            }
        }
        libusb_exit(m_usbContext);
        m_usbContext = nullptr;
    }
#endif
    delete m_config;
    delete ui;
}

bool MainWindow::isInitialized() const {
    return m_initPassed;
}

MainWindow::IpcSetupResult MainWindow::ipcSetupResult() const {
    return m_ipcSetupResult;
}

void MainWindow::resetCEmu() {
    ipcCloseConnected();
    m_needReload = true;
    m_needFullReset = true;
    close();
}

void MainWindow::resetGui() {
    ipcCloseConnected();
    m_config->remove(SETTING_SCREEN_SKIN);
    m_config->remove(SETTING_SCREEN_SCALE);
    m_config->remove(SETTING_SCREEN_UPSCALE);
    m_config->remove(SETTING_SCREEN_FULLSCREEN);
    m_config->remove(SETTING_WINDOW_FULLSCREEN);
    m_config->remove(SETTING_WINDOW_GEOMETRY);
    m_config->remove(SETTING_WINDOW_POSITION);
    m_config->remove(SETTING_WINDOW_MEMORY_DOCKS);
    m_config->remove(SETTING_WINDOW_MEMORY_DOCK_ASCII);
    m_config->remove(SETTING_WINDOW_MEMORY_DOCK_BYTES);
    m_config->remove(SETTING_WINDOW_VISUALIZER_DOCKS);
    m_config->remove(SETTING_WINDOW_VISUALIZER_CONFIG);
    m_config->remove(SETTING_WINDOW_STATE);
    m_config->remove(SETTING_WINDOW_MENUBAR);
    m_config->remove(SETTING_WINDOW_STATUSBAR);
    m_config->remove(SETTING_WINDOW_SEPARATOR);
    m_config->remove(SETTING_UI_EDIT_MODE);
    m_config->remove(SETTING_UI_THEME);
    m_needReload = true;
    close();
}

bool MainWindow::isReload() const {
    return m_needReload;
}

bool MainWindow::isResetAll() const {
    if (m_needFullReset) {
        QFile(m_config->value(SETTING_IMAGE_PATH).toString()).remove();
        QFile(m_config->value(SETTING_DEBUGGER_IMAGE_PATH).toString()).remove();
        if (m_keepSetup) {
            m_config->remove(SETTING_WINDOW_FULLSCREEN);
            m_config->remove(SETTING_IMAGE_PATH);
            m_config->remove(SETTING_DEBUGGER_IMAGE_PATH);
            m_config->remove(SETTING_SCREEN_SKIN);
            m_config->remove(SETTING_WINDOW_POSITION);
            m_config->remove(SETTING_WINDOW_GEOMETRY);
            m_config->remove(SETTING_WINDOW_STATE);
            m_config->remove(SETTING_WINDOW_MEMORY_DOCKS);
            m_config->remove(SETTING_UI_EDIT_MODE);
            m_config->remove(SETTING_WINDOW_MENUBAR);
            m_config->remove(SETTING_WINDOW_STATUSBAR);
            m_config->remove(SETTING_WINDOW_SEPARATOR);
            m_config->sync();
        } else {
            QFile(m_pathConfig).remove();
        }
    }
    return m_needFullReset;
}

void MainWindow::stateToPath(const QString &path) {
    if (guiDebug) {
        debugSync();
    }
    emu.save(EMU_DATA_IMAGE, appDir().absoluteFilePath(path));
}

void MainWindow::stateFromPath(const QString &path) {
    QString prev = m_pathImage;
    m_pathImage = appDir().absoluteFilePath(path);
    emuLoad(EMU_DATA_IMAGE);
    m_pathImage = prev;
}

void MainWindow::stateFromFile() {
    QString path = QFileDialog::getOpenFileName(this, tr("Select saved image to restore from"),
                                                      m_dir.absolutePath(),
                                                      tr("CEmu images (*.ce);;All files (*.*)"));
    if (!path.isEmpty()) {
        m_dir = QFileInfo(path).absoluteDir();
        stateFromPath(path);
    }
}

void MainWindow::stateToFile() {
    QString path = QFileDialog::getSaveFileName(this, tr("Set image to save to"),
                                                      m_dir.absolutePath(),
                                                      tr("CEmu images (*.ce);;All files (*.*)"));
    if (!path.isEmpty()) {
        m_dir = QFileInfo(path).absoluteDir();
        stateToPath(path);
    }
}

void MainWindow::romExport() {
    QString filter = tr("ROM images (*.rom)");
    QString path = QFileDialog::getSaveFileName(this, tr("Set ROM image to save to"),
                                                m_dir.absolutePath(),
                                                filter, &filter);
    if (!path.isEmpty()) {
        m_dir = QFileInfo(path).absoluteDir();
        emu.save(EMU_DATA_ROM, path);
    }
}

void MainWindow::ramExport() {
    QString filter = tr("RAM images (*.ram)");
    QString path = QFileDialog::getSaveFileName(this, tr("Set RAM image to save to"),
                                                m_dir.absolutePath(),
                                                filter, &filter);
    if (!path.isEmpty()) {
        m_dir = QFileInfo(path).absoluteDir();
        emu.save(EMU_DATA_RAM, path);
    }
}

void MainWindow::ramImport() {
    QString path = QFileDialog::getOpenFileName(this, tr("Select RAM image to load"),
                                                      m_dir.absolutePath(),
                                                      tr("RAM images (*.ram);;All files (*.*)"));
    if (!path.isEmpty()) {
        m_dir = QFileInfo(path).absoluteDir();
        m_pathRam = path;
        emuLoad(EMU_DATA_RAM);
    }
}

void MainWindow::dropEvent(QDropEvent *e) {
    if (m_isSendingRom) {
        setRom(m_dragRom);
        equatesRefresh();
    } else {
        sendingHandler->dropOccured(e, LINK_FILE);
    }
}

void MainWindow::dragEnterEvent(QDragEnterEvent *e) {

    // check if we are dragging a rom file
    m_dragRom = sendingROM(e, &m_isSendingRom);

    if (!m_isSendingRom) {
        sendingHandler->dragOccured(e);
    }
}

void MainWindow::emuSaved(bool success) {
    if (!success) {
        QMessageBox::warning(this, MSG_WARNING, tr("Saving failed. Please check write permissions in settings directory."));
    }

    if (m_shutdown) {
        close();
    }
}

void MainWindow::closeEvent(QCloseEvent *e) {
    guiEmuValid = false;

    if (!m_shutdown) {
        m_shutdown = true;

        com.idClose();

        if (!m_initPassed) {
            QMainWindow::closeEvent(e);
            return;
        }

        if (guiDebugBasic) {
            debugBasic(false);
        }

        if (guiDebug) {
            debugToggle();
        }

        if (guiReceive) {
            varToggle();
        }

        if (!m_needReload) {
            saveSettings();

            if (m_config->value(SETTING_SAVE_ON_CLOSE).toBool()) {
                stateToPath(m_pathImage);
                e->ignore();
                return;
            }
        }
    }

    emu.stop();
    QMainWindow::closeEvent(e);
}

void MainWindow::console(const QString &str, int type) const {
    if (m_nativeConsole) {
        fputs(str.toStdString().c_str(), type == EmuThread::ConsoleErr ? stderr : stdout);
    } else {
        QTextCharFormat format = ui->console->currentCharFormat();
        if (type == EmuThread::ConsoleNorm) {
            format.setFontWeight(QFont::Normal);
        } else {
            format.setFontWeight(QFont::Black);
        }
        QTextCursor cur(ui->console->document());
        cur.movePosition(QTextCursor::End);
        cur.insertText(str, format);
        if (ui->checkAutoScroll->isChecked()) {
            ui->console->setTextCursor(cur);
        }
    }
}

void MainWindow::console(int type, const char *str, int size) {
    if (size == -1) {
        size = static_cast<int>(strlen(str));
    }
    if (m_nativeConsole) {
        fwrite(str, sizeof(char), static_cast<size_t>(size), type == EmuThread::ConsoleErr ? stderr : stdout);
    } else {
        static int state = CONSOLE_ESC;
        const char *tok;
        const QColor lookup[8] = { Qt::black, Qt::red, Qt::green, Qt::yellow, Qt::blue, Qt::magenta, Qt::cyan, Qt::white };

        if ((tok = static_cast<const char*>(memchr(str, '\x1B', static_cast<size_t>(size))))) {
            QTextCharFormat format = ui->console->currentCharFormat();
            if (tok != str) {
                console(QString::fromUtf8(str, static_cast<int>(tok - str)), type);
                size -= tok - str;
            }
            do {
                while(--size > 0) {
                    char x = *tok++;
                    switch (state) {
                        case CONSOLE_ESC:
                            if (x == '\x1B') {
                                state = CONSOLE_BRACKET;
                            }
                            break;
                        case CONSOLE_BRACKET:
                            if (x == '[') {
                                state = CONSOLE_PARSE;
                            } else {
                                state = CONSOLE_ESC;
                            }
                            break;
                        case CONSOLE_PARSE:
                            switch (x) {
                                case '0':
                                    state = CONSOLE_ENDVAL;
                                    format.clearBackground();
                                    format.clearForeground();
                                    break;
                                case '3':
                                    state = CONSOLE_FGCOLOR;
                                    break;
                                case '4':
                                    state = CONSOLE_BGCOLOR;
                                    break;
                                default:
                                    state = CONSOLE_ESC;
                                    format.clearBackground();
                                    format.clearForeground();
                                    ui->console->setCurrentCharFormat(format);
                                    break;
                            }
                            break;
                        case CONSOLE_FGCOLOR:
                            if (x >= '0' && x <= '7') {
                                state = CONSOLE_ENDVAL;
                                format.setForeground(lookup[x - '0']);
                            } else {
                                state = CONSOLE_ESC;
                            }
                            break;
                        case CONSOLE_BGCOLOR:
                            if (x >= '0' && x <= '7') {
                                state = CONSOLE_ENDVAL;
                                format.setBackground(lookup[x - '0']);
                            } else {
                                state = CONSOLE_ESC;
                            }
                            break;
                        case CONSOLE_ENDVAL:
                            if (x == ';') {
                                state = CONSOLE_PARSE;
                            } else if (x == 'm') {
                                ui->console->setCurrentCharFormat(format);
                                state = CONSOLE_ESC;
                            } else {
                                state = CONSOLE_ESC;
                            }
                            break;
                        default:
                            state = CONSOLE_ESC;
                            break;
                    }
                    if (state == CONSOLE_ESC) {
                        break;
                    }
                }
                if (size > 0) {
                    const char *tokn = static_cast<const char*>(memchr(tok, '\x1B', static_cast<size_t>(size)));
                    if (tokn) {
                        console(QString::fromUtf8(tok, static_cast<int>(tokn - tok)), type);
                        size -= tokn - tok;
                    } else {
                        console(QString::fromUtf8(tok, static_cast<int>(size)), type);
                    }
                    tok = tokn;
                } else {
                    tok = nullptr;
                }
            } while (tok);
        } else {
            console(QString::fromUtf8(str, size), type);
        }
    }
}

void MainWindow::consoleClear() {
    if (m_nativeConsole) {
        int ret;
#ifdef _WIN32
        ret = system("cls");
#else
        ret = system("clear");
#endif
        if (ret == -1) {
            console(QStringLiteral("[CEmu] Error clearing console\n"), EmuThread::ConsoleErr);
        }
    } else {
        ui->console->clear();
    }
}

void MainWindow::consoleSearch() {
    if (m_nativeConsole || !ui->console->isEnabled()) {
        return;
    }

    bool ok = false;
    const QString selected = ui->console->textCursor().selectedText();
    const QString initial = selected.isEmpty() ? m_consoleSearchStr : selected;
    QString search = QInputDialog::getText(this, tr("Find Console Text"),
                                           tr("Find:"), QLineEdit::Normal,
                                           initial, &ok);
    if (!ok || search.isEmpty()) {
        return;
    }

    m_consoleSearchStr = search;
    consoleFindNext();
}

void MainWindow::consoleFindNext() {
    if (m_consoleSearchStr.isEmpty()) {
        return;
    }

    ui->console->setFocus();
    if (ui->console->find(m_consoleSearchStr)) {
        return;
    }

    const QTextCursor previous = ui->console->textCursor();
    QTextCursor cursor = previous;
    cursor.movePosition(QTextCursor::Start);
    ui->console->setTextCursor(cursor);
    if (!ui->console->find(m_consoleSearchStr)) {
        ui->console->setTextCursor(previous);
        QMessageBox::warning(this, MSG_WARNING, tr("String not found."));
    }
}

void MainWindow::consoleStr() {
    if (int available = emu.read.available()) {
        int remaining = CONSOLE_BUFFER_SIZE - emu.readPos;
        emu.read.acquire(available);

        console(emu.type, emu.buffer + emu.readPos, available < remaining ? available : remaining);
        if (available < remaining) {
            emu.readPos += available;
        } else if (available == remaining) {
            emu.readPos = 0;
        } else {
            emu.readPos = available - remaining;
            console(emu.type, emu.buffer, emu.readPos);
        }

        emu.write.release(available);
    }
}

void MainWindow::showAsicRevInfo(const QList<int>& supportedRevs, int loadedRev, int defaultRev, bool python) {
    QString defaultRevStr = ui->comboBoxAsicRev->itemText(defaultRev);
    ui->comboBoxAsicRev->setItemText(0, tr("Auto (%0)").arg(defaultRevStr));

    QString loadedRevStr = ui->comboBoxAsicRev->itemText(loadedRev);
    if (python) {
        loadedRevStr += " Python";
    }
    ui->currAsicRev->setText(tr("Current: %0 (change requires reset)").arg(loadedRevStr));

    m_supportedRevs = supportedRevs;
    setAsicValidRevisions();

    if (loadedRev != defaultRev || ui->comboBoxAsicRev->currentIndex() != 0) {
        ui->comboBoxAsicRev->setCurrentIndex(loadedRev);
    }

    setCalcSkinTopFromType(python);
    ui->labelArmRom->setVisible(python);
    ui->pathArmRom->setVisible(python);
    ui->buttonChangeArmRom->setVisible(python);
    ui->buttonClearArmRom->setVisible(python);
}

void MainWindow::showEmuSpeed(double emuTime) {
    static double emuRunTime = 0;
    static uint32_t emuRunCount = 0;
    emuRunTime += emuTime;
    emuRunCount++;
    if (m_timerEmuTriggered && emuRunTime > 0) {
        unsigned int speed = (unsigned int)round(emuRunCount * 100.0 / emuRunTime);
        m_speedLabel.setText(QStringLiteral("  ") + tr("Emulated Speed: ") + QString::number(speed) + QStringLiteral("%"));
        emuRunTime = emuRunCount = 0;
        m_timerEmuTriggered = false;
    }
}

void MainWindow::timeoutEmuSpeed() {
    m_speedLabel.setText(QStringLiteral("  ") + tr("Emulated Speed: ") + tr("N/A"));
}

void MainWindow::showFpsSpeed(double emuFps, double guiFps) {
    static double guiFpsPrev = 0;
    static double emuFpsPrev = 0;
    if (emuFps && (emuFps < emuFpsPrev - 0.01 || emuFps > emuFpsPrev + 0.01)) {
        ui->maxFps->setText(tr("Actual FPS: ") + QString::number(emuFps, 'f', 2));
        emuFpsPrev = emuFps;
    }
    if (guiFps < guiFpsPrev - 0.01 || guiFps > guiFpsPrev + 0.01) {
        m_fpsLabel.setText("FPS: " + (guiFps ? QString::number(guiFps, 'f', 2) : tr("N/A")));
        guiFpsPrev = guiFps;
    }
}

void MainWindow::timeoutFpsSpeed() {
    showFpsSpeed(0.0, 0.0);
}

void MainWindow::lcdUpdate(double emuFps) {
    static double guiFrameTime = 0;
    static uint32_t guiFrameCount = 0;
    guiFrameTime += ui->lcd->refresh();
    guiFrameCount++;
    if (m_timerFpsTriggered && guiFrameTime > 0) {
        showFpsSpeed(emuFps, guiFrameCount / guiFrameTime);
        guiFrameTime = guiFrameCount = 0;
        m_timerFpsTriggered = false;
    }
}

void MainWindow::showStatusMsg(const QString &str) {
    m_msgLabel.setText(str);
}

void MainWindow::setRom(const QString &path) {
    m_pathRom = QDir::cleanPath(appDir().absoluteFilePath(path));
    m_config->setValue(SETTING_ROM_PATH, m_pathRom);
    ui->pathRom->setText(m_portable ? appDir().relativeFilePath(m_pathRom) : m_pathRom);
    emuLoad(EMU_DATA_ROM);
}

bool MainWindow::runSetup() {
    RomSelection *romWizard = new RomSelection();
    romWizard->setWindowModality(Qt::NonModal);
    romWizard->exec();

    const QString path = romWizard->getRomPath();

    delete romWizard;

    if (path.isEmpty()) {
        return false;
    } else {
        setRom(path);
    }

    return true;
}

void MainWindow::screenshotSave(const QString& nameFilter, const QString& defaultSuffix, const QString& temppath) {
    QFileDialog dialog(this);

    dialog.setAcceptMode(QFileDialog::AcceptSave);
    dialog.setFileMode(QFileDialog::AnyFile);
    dialog.setDirectory(m_dir);
    dialog.setNameFilter(nameFilter);
    dialog.setWindowTitle(tr("Save Screen"));
    dialog.setDefaultSuffix(defaultSuffix);
    dialog.exec();

    if (!(dialog.selectedFiles().isEmpty())) {
        QStringList selected = dialog.selectedFiles();
        QString filename = selected.first();
        if (filename.isEmpty()) {
            QFile::remove(temppath);
        } else {
            QFile::remove(filename);
            QFile::rename(temppath, filename);
        }
    } else {
        QFile::remove(temppath);
    }
    m_dir.setPath(dialog.directory().absolutePath());
}

void MainWindow::screenshot() {
    QString path = QDir::tempPath() + QDir::separator() + QStringLiteral("cemu_tmp.img");
    if (!ui->lcd->getImage().save(path, "PNG", 0)) {
        QMessageBox::critical(this, MSG_ERROR, tr("Failed to save screenshot."));
    }

    screenshotSave(tr("PNG images (*.png)"), QStringLiteral("png"), path);
}

void MainWindow::lcdCopy() const {
    QApplication::clipboard()->setImage(ui->lcd->getImage(), QClipboard::Clipboard);
}

#ifdef PNG_WRITE_APNG_SUPPORTED
void MainWindow::recordAnimated() {
    static QString path;

    if (guiDebug || guiSend) {
        return;
    }

    if (path.isEmpty()) {
        if (m_recording) {
            return;
        }
        path = QDir::tempPath() + QDir::separator() + QStringLiteral("apng_tmp.png");
        apng_start(path.toStdString().c_str(), ui->apngSkip->value());
        showStatusMsg(tr("Recording..."));
    } else {
        showStatusMsg(tr("Saving Recording..."));
        if (apng_stop()) {
            int res;

            QFileDialog dialog(this);

            dialog.setAcceptMode(QFileDialog::AcceptSave);
            dialog.setFileMode(QFileDialog::AnyFile);
            dialog.setDirectory(m_dir);
            dialog.setNameFilter(tr("PNG images (*.png)"));
            dialog.setWindowTitle(tr("Save Recorded PNG"));
            dialog.setDefaultSuffix(QStringLiteral("png"));
            res = dialog.exec();

            QFile(path).remove();
            m_dir = dialog.directory();
            path.clear();

            if (res == QDialog::Accepted) {
                QStringList selected = dialog.selectedFiles();
                QString filename = selected.first();
                recordSave(filename);
            } else {
                recordControlUpdate();
            }
        } else {
            QMessageBox::critical(this, MSG_ERROR, tr("A failure occured during PNG recording."));
            m_msgLabel.clear();
            path.clear();
        }
        return;
    }

    m_recording = true;
    ui->apngSkip->setEnabled(false);
    ui->actionRecordAnimated->setChecked(true);
    ui->buttonRecordAnimated->setText(tr("Stop and Save..."));
    ui->actionRecordAnimated->setText(tr("Stop Recording and Save..."));
}

void MainWindow::recordSave(const QString &filename) {
    ui->apngSkip->setEnabled(false);
    ui->actionRecordAnimated->setEnabled(false);
    ui->buttonRecordAnimated->setEnabled(false);
    ui->buttonRecordAnimated->setText(tr("Saving..."));
    ui->actionRecordAnimated->setText(tr("Saving Animated PNG..."));

    RecordingThread *thread = new RecordingThread();
    connect(thread, &RecordingThread::done, this, &MainWindow::recordControlUpdate);
    connect(thread, &RecordingThread::finished, thread, &QObject::deleteLater);
    thread->m_filename = filename;
    thread->m_optimize = m_optimizeRecording;
    thread->start();
}

void MainWindow::recordControlUpdate() {
    m_recording = false;
    ui->apngSkip->setEnabled(true);
    ui->actionRecordAnimated->setEnabled(true);
    ui->buttonRecordAnimated->setEnabled(true);
    ui->actionRecordAnimated->setChecked(false);
    ui->buttonRecordAnimated->setText(tr("Record"));
    ui->actionRecordAnimated->setText(tr("Start Recording Animated PNG"));
    m_msgLabel.clear();
}

void RecordingThread::run() {
    apng_save(m_filename.toStdString().c_str(), m_optimize);
    emit done();
}
#endif

void MainWindow::showAbout() {
    QMessageBox *aboutBox = new QMessageBox(this);

    aboutBox->setStyleSheet("QLabel{min-width: 620px;}");
    aboutBox->setWindowTitle(tr("About CEmu"));

    QAbstractButton *buttonUpdateCheck = aboutBox->addButton(tr("Check for updates"), QMessageBox::ActionRole);
    connect(buttonUpdateCheck, &QAbstractButton::clicked, this, [this](){ this->checkUpdate(true); });

    QAbstractButton *buttonCopyVersion = aboutBox->addButton(tr("Copy version"), QMessageBox::ActionRole);
    // Needed to prevent the button from closing the dialog
    (void)buttonCopyVersion->disconnect();
    connect(buttonCopyVersion, &QAbstractButton::clicked, this, [buttonCopyVersion](){ QApplication::clipboard()->setText("CEmu " CEMU_VERSION " (git: " CEMU_GIT_SHA ")", QClipboard::Clipboard); buttonCopyVersion->setEnabled(false); buttonCopyVersion->setText(tr("Version copied!")); });

    QAbstractButton *okButton = aboutBox->addButton(QMessageBox::Ok);
    okButton->setFocus();

    aboutBox->setText(tr("%1<h3>CEmu %2</h3>"
                         "<a href='https://github.com/CE-Programming/CEmu'>On GitHub</a><br>"
                         "<br>Main authors:<br>%3"
                         "<br>Other contributors include:<br>%4"
                         "<br>Translations provided by:<br>%5"
                         "<br>Many thanks to the following projects: %6<br>In-program icons are courtesy of %7.<br>"
                         "<br>CEmu is licensed under the %8, and is not a TI product nor is it affiliated to/endorsed by TI.<br><br>")
                         .arg(QStringLiteral("<img src=':/icons/resources/icons/icon.png' align='right'>"),
                              QStringLiteral(CEMU_VERSION " <small><i>(git: " CEMU_GIT_SHA ")</i></small>"),
                              QStringLiteral("- Matt Waltz (<a href='https://github.com/mateoconlechuga'>MateoConLechuga</a>)<br>"
                                             "- Jacob Young (<a href='https://github.com/jacobly0'>jacobly0</a>)<br>"
                                             "- Brendan Fletcher (<a href='https://github.com/calc84maniac'>calc84maniac</a>)<br>"
                                             "- Adrien Bertrand (<a href='https://github.com/adriweb'>adriweb</a>)<br>"),
                              QStringLiteral("- Zachary Wassall (<a href='https://github.com/runer112'>Runer112</a>)<br>"
                                             "- Albert Huang (<a href='https://github.com/alberthdev'>alberthdev</a>)<br>"
                                             "- Lionel Debroux (<a href='https://github.com/debrouxl'>debrouxl</a>)<br>"
                                             "- Fabian Vogt (<a href='https://github.com/Vogtinator'>Vogtinator</a>)<br>"
                                             "- Arsam Marashi (<a href='https://github.com/Sightem'>Sightem</a>)<br>"),
                              QStringLiteral("Matt Waltz (ES), Adrien Bertrand (FR), Stephan Paternotte &amp; Peter Tillema (NL), Jerry23011 (ZH)<br>"),
                              QStringLiteral("<a href='https://github.com/KnightOS/z80e'>z80e</a>, "
                                             "<a href='https://github.com/nspire-emus/firebird'>Firebird Emu</a>, "
                                             "<a href='https://github.com/debrouxl/tilibs'>tilibs</a>, "
                                             "<a href='https://github.com/adriweb/tivars_lib_cpp'>tivars_lib_cpp</a>."),
                              QStringLiteral("<a href='https://www.fatcow.com/free-icons'>FatCow's 'Farm-Fresh Web Icons'</a>"),
                              QStringLiteral("<a href='https://www.gnu.org/licenses/gpl-3.0.html'>GPLv3</a>")
                          ));

    aboutBox->setTextInteractionFlags(Qt::TextSelectableByMouse);
    aboutBox->setTextFormat(Qt::RichText);
#ifdef COPROC_DEBUG_SUPPORT
    QFile capstoneLicense(QStringLiteral(":/licenses/capstone.txt"));
    QFile llvmLicense(QStringLiteral(":/licenses/capstone-llvm.txt"));
    if (capstoneLicense.open(QIODevice::ReadOnly) && llvmLicense.open(QIODevice::ReadOnly)) {
        aboutBox->setDetailedText(QString::fromUtf8(capstoneLicense.readAll()) + QStringLiteral("\n")
                                  + QString::fromUtf8(llvmLicense.readAll()));
    }
#endif
    aboutBox->setWindowModality(Qt::NonModal);
    aboutBox->setAttribute(Qt::WA_DeleteOnClose);
    aboutBox->show();
}

void MainWindow::contextLcd(const QPoint &posa) const {
    QMenu menu;
    QPoint globalPos = ui->lcd->mapToGlobal(posa);
    menu.addMenu(ui->menuFile);
    menu.addMenu(ui->menuCalculator);
    menu.addMenu(ui->menuCapture);
    menu.addMenu(m_menuDocks);
    menu.addMenu(ui->menuExtras);
    menu.exec(globalPos);
}

void MainWindow::consoleModified() {
    ui->console->clear();
    if (ui->radioConsole->isChecked()) {
        ui->console->setEnabled(false);
        console(tr("[CEmu] Dock output redirected to stdout. Use the radio button to enable dock."));
    } else {
        ui->console->setEnabled(true);
    }
    m_nativeConsole = ui->radioConsole->isChecked();
    m_config->setValue(SETTING_NATIVE_CONSOLE, m_nativeConsole);
}

void MainWindow::pauseEmu(Qt::ApplicationState state) {
    if (m_pauseOnFocus) {
        if (state == Qt::ApplicationInactive) {
            emu.setSpeed(0);
        }
        if (state == Qt::ApplicationActive) {
            setEmuSpeed(m_config->value(SETTING_EMUSPEED).toInt());
        }
    }
}

// ------------------------------------------------
//  Linking things
// ------------------------------------------------

void MainWindow::varReceive(std::function<void(bool)> recvAction) {
    if (guiDebug) {
        recvAction(false);
    } else {
        m_recvAction = std::move(recvAction);
        emu.receive();
    }
}

void MainWindow::varToggle() {
    guiReceive = !guiReceive;
    varUpdate();
    varShow();
}

void MainWindow::varSelect() {
    if (guiDebug) {
       return;
    }

    QStringList fileNames = varDialog(QFileDialog::AcceptOpen, tr("TI Variable (*.8xp *.8xv *.8xl *.8xn *.8xm *.8xy *.8xg *.8xs *.8xd *.8xw *.8xc *.8xl *.8xz *.8xt *.8ca *.8cg *.8ci *.8ek *.8yu *.8eu *.8pu *.b84 *.b83);;All Files (*.*)"), Q_NULLPTR);

    sendingHandler->sendFiles(fileNames, LINK_FILE);
}

QStringList MainWindow::varDialog(QFileDialog::AcceptMode mode, const QString &name_filter, const QString &defaultSuffix) {
    QFileDialog dialog(this);
    int good;

    dialog.setDefaultSuffix(defaultSuffix);
    dialog.setAcceptMode(mode);
    dialog.setFileMode(mode == QFileDialog::AcceptOpen ? QFileDialog::ExistingFiles : QFileDialog::AnyFile);
    dialog.setDirectory(m_dir);
    dialog.setNameFilter(name_filter);
    good = dialog.exec();

    m_dir.setPath(dialog.directory().absolutePath());

    if (good) {
        return dialog.selectedFiles();
    }

    return QStringList();
}

void MainWindow::varPressed(const QModelIndex &index) {
    QModelIndex nameIndex = index.sibling(index.row(), VarTableModel::VAR_NAME_COL);
    if (!nameIndex.isValid()) {
        return;
    }
    calc_var_t var = nameIndex.data(Qt::UserRole).value<calc_var_t>();
    if (calc_var_is_asmprog(&var)) {
        return;
    } else if (!calc_var_is_internal(&var) || var.name[0] == '#') {
        std::string str;
        try {
            str = calc_var_content_string(var);
        } catch(...) {
            return;
        }
        bool isHexAppVar = var.type == CALC_VAR_TYPE_APP_VAR && !calc_var_is_python_appvar(&var);
        BasicCodeViewerWindow *codePopup = new BasicCodeViewerWindow(this, !isHexAppVar);
        codePopup->setVariableName(nameIndex.data().toString());
        codePopup->setWindowModality(Qt::NonModal);
        codePopup->setAttribute(Qt::WA_DeleteOnClose);
        const bool tiBasic = calc_var_is_prog(&var);
        codePopup->setOriginalCode(QString::fromStdString(str), tiBasic);
        codePopup->setArchived(var.archived);
        tivars::TIVarType varType;
        size_t varNameLength = var.namelen - calc_var_is_list(&var);
        while (varNameLength && var.name[varNameLength - 1] == 0) {
            varNameLength--;
        }
        const bool indexedName = var.name[0] == 0x3C || var.name[0] == 0x5C ||
                                 var.name[0] == 0x5D || var.name[0] == 0x5E ||
                                 var.name[0] == 0x60 || var.name[0] == 0x61 ||
                                 var.name[0] == 0xAA;
        const std::string varFileName = var.named || indexedName
            ? std::string(reinterpret_cast<const char *>(var.name), varNameLength)
            : std::string(calc_var_name_to_utf8(var.name, var.namelen, var.named));
        bool editable = !calc_var_is_internal(&var) &&
                        !(var.type == CALC_VAR_TYPE_EQU && var.name[0] == '$');
        try {
            if (var.type == CALC_VAR_TYPE_APP_VAR) {
                const data_t data(var.data, var.data + var.size);
                varType = tivars::TIVarType::createFromName(tivars::TypeHandlers::detectStructuredAppVarTypeName(data));
            } else {
                varType = tivars::TIVarType::createFromID(static_cast<uint8_t>(var.type));
            }
            const auto makeData = std::get<0>(varType.getHandlers());
            const tivars::TIModel model{"83PCEEP"};
            editable = editable
                    && tivars::TIVarTypes::isValidID(static_cast<uint8_t>(var.type))
                    && model.supportsType(varType)
                    && makeData
                    && makeData != &tivars::TypeHandlers::DummyHandler::makeDataFromString;
            if (editable) {
                tivars::TIVarFile::createNew(varType, varFileName, model);
            }
        } catch (...) {
            editable = false;
        }
        if (editable) {
            codePopup->setEditable(true);
            connect(codePopup, &BasicCodeViewerWindow::saveRequested, this, [this, codePopup, varType, varFileName, tiBasic](const QString &code, bool archived) {
                if (guiSend || guiDebug) {
                    QMessageBox::warning(codePopup, MSG_WARNING,
                                         tr("Cannot save a variable while another transfer or the debugger is active."));
                    return;
                }

                const tivars::TIModel model{"83PCEEP"};
                const QString extension = QString::fromStdString(varType.getExts().at(model.getOrderId()));
                QTemporaryFile temporaryFile(QDir::tempPath() + QDir::separator()
                                           + QStringLiteral("CEmu-variable-XXXXXX.") + extension);
                if (!temporaryFile.open()) {
                    QMessageBox::warning(codePopup, MSG_ERROR, tr("Could not create a temporary variable file."));
                    return;
                }
                temporaryFile.setAutoRemove(false);
                const QString temporaryPath = temporaryFile.fileName();
                temporaryFile.close();

                try {
                    tivars::TIVarFile variable = tivars::TIVarFile::createNew(varType, varFileName, model);
                    variable.setContentFromString(tiBasic ? ti_basic_prepare_source(code.toStdString())
                                                          : code.toStdString());
                    variable.setArchived(archived);
                    variable.saveVarToFile(temporaryPath.toStdString());
                } catch (const std::exception &e) {
                    QFile::remove(temporaryPath);
                    QMessageBox::warning(codePopup, MSG_ERROR, tr("Could not save the variable: ") + QString::fromUtf8(e.what()));
                    return;
                }

                if (sendingHandler->sendTemporaryFiles({temporaryPath}, archived ? LINK_ARCH : LINK_RAM)) {
                    codePopup->saveStarted();
                }
            });
            connect(sendingHandler, &SendingHandler::sendCompleted, codePopup, &BasicCodeViewerWindow::saveFinished);
        }
        codePopup->show();
    }
}

void MainWindow::emuBlocked(int req) {
    switch (req) {
        default:
        case EmuThread::RequestNone:
        case EmuThread::RequestPause:
            break;
        case EmuThread::RequestReceive:
            if (m_recvAction) {
                m_recvAction(true);
                m_recvAction = nullptr;
            } else {
                emu.unblock();
            }
            break;
    }
}

void MainWindow::varUpdate() const {
    ui->buttonEnableVarList->setText(guiReceive ? tr("Hide Calculator Variables") : tr("View Calculator Variables"));
    ui->buttonRefreshVarList->setEnabled(guiReceive);
    ui->filterVarList->setEnabled(guiReceive);
    ui->buttonReceiveFiles->setEnabled(guiReceive);
    ui->buttonReceiveFile->setEnabled(guiReceive);
    ui->emuVarView->setEnabled(guiReceive);
}

void MainWindow::varShow() {
    if (!guiReceive) {
        m_recvAction = nullptr;

        m_varTableModel->clear();
    } else {
        if (m_recvAction) {
            return;
        }

        varReceive([this](bool isBlocked) {
            m_varTableModel->refresh();
            if (isBlocked) {
                emu.unblock();
            }
        });
    }
}

void MainWindow::varSaveSelected() {
    QVector<calc_var_t> selectedVars;
    QStringList fileNames;
    for (int currRow = 0; currRow < ui->emuVarView->model()->rowCount(); currRow++) {
        QModelIndex nameIndex = ui->emuVarView->model()->index(currRow, VarTableModel::VAR_NAME_COL);
        if (nameIndex.data(Qt::CheckStateRole) == Qt::Checked) {
            selectedVars.append(nameIndex.data(Qt::UserRole).value<calc_var_t>());
        }
    }
    if (selectedVars.size() < 2) {
        QMessageBox::warning(this, MSG_WARNING, tr("Select at least two files to group"));
    } else {
        fileNames = varDialog(QFileDialog::AcceptSave, tr("TI Group (*.8cg);;All Files (*.*)"), QStringLiteral("8cg"));
        if (fileNames.size() == 1) {
            varReceive([this, fileName = std::move(fileNames.first()), selectedVars = std::move(selectedVars)](bool isBlocked) {
                int status = emu_receive_variable(fileName.toUtf8(), selectedVars.constData(), selectedVars.size());
                if (isBlocked) {
                    emu.unblock();
                }
                if (status != LINK_GOOD) {
                    QMessageBox::critical(this, MSG_ERROR, tr("Transfer error, see console for information:\nFile: ") + fileName);
                } else {
                    QMessageBox::information(this, MSG_INFORMATION, tr("Transfer completed successfully."));
                }
            });
        }
    }
}

void MainWindow::varSaveSelectedFiles() {
    QFileDialog dialog(this);
    dialog.setFileMode(QFileDialog::Directory);
    dialog.setOption(QFileDialog::ShowDirsOnly, true);

    dialog.setDirectory(m_dir);
    int good = 0;

    for (int currRow = 0; currRow < ui->emuVarView->model()->rowCount(); currRow++) {
        if (ui->emuVarView->model()->index(currRow, VarTableModel::VAR_NAME_COL).data(Qt::CheckStateRole) == Qt::Checked) {
            good = 1;
            break;
        }
    }

    if (!good) {
        QMessageBox::warning(this, MSG_WARNING, tr("Select at least one file to transfer"));
        return;
    }

    good = dialog.exec();
    m_dir.setPath(dialog.directory().absolutePath());

    if (!good) {
        return;
    }

    varReceive([this, dir = dialog.directory().absolutePath()](bool isBlocked) {
        QString name;
        QString filename;
        QString errMsg;

        for (int currRow = 0; currRow < ui->emuVarView->model()->rowCount(); currRow++) {
            QModelIndex nameIndex = ui->emuVarView->model()->index(currRow, VarTableModel::VAR_NAME_COL);
            if (nameIndex.data(Qt::CheckStateRole) == Qt::Checked) {
                calc_var_t var, varName = nameIndex.data(Qt::UserRole).value<calc_var_t>();
                // Find the variable first to ensure the current type is used for the file extension
                if (!vat_search_find(&varName, &var)) {
                    if (calc_var_is_list(&varName)) {
                        // Remove any linked formula before generating filename
                        varName.name[varName.namelen - 1] = 0;
                    }
                    name = QString(calc_var_name_to_utf8(varName.name, varName.namelen, varName.named));
                    errMsg = tr("Transfer error, variable no longer exists: ") + name;
                    break;
                }
                if (calc_var_is_list(&var)) {
                    // Remove any linked formula before generating filename
                    var.name[var.namelen - 1] = 0;
                }

                name = QString(calc_var_name_to_utf8(var.name, var.namelen, var.named));
                filename = dir + "/" + name + "." + m_varExtensions[var.type];

                if (emu_receive_variable(filename.toStdString().c_str(), &var, 1) != LINK_GOOD) {
                    errMsg = tr("Transfer error, see console for information:\nFile: ") + filename;
                    break;
                }
            }
        }
        if (isBlocked) {
            emu.unblock();
        }

        if (errMsg.isEmpty()) {
            QMessageBox::information(this, MSG_INFORMATION, tr("Transfer completed successfully."));
        } else {
            QMessageBox::critical(this, MSG_ERROR, errMsg);
        }
    });
}

void MainWindow::varResend() {
    sendingHandler->resendSelected();
}

void MainWindow::varClipboardListToL1() {
    QString cbStr = qApp->clipboard()->text().replace(" ", "").trimmed();
    while (cbStr.endsWith(','))
    {
        cbStr.chop(1);
        cbStr = cbStr.trimmed();
    }

    if (cbStr.isEmpty()) {
        QMessageBox::warning(this, MSG_WARNING, tr("Empty clipboard"));
        return;
    }

    const QString tempFilePath = QDir::tempPath() + QDir::separator() + QStringLiteral("CEmu_temp_listl1.8xl");

    ui->buttonClipboardListToL1->setEnabled(false);

    bool ok = false;

    try
    {
        tivars::TIVarFile testRealList = tivars::TIVarFile::createNew("RealList", "\x5D\x00"); // L₁
        testRealList.setContentFromString(cbStr.toStdString());
        testRealList.saveVarToFile(tempFilePath.toStdString());
        ok = true;
    } catch (const std::exception &e)
    {
        QMessageBox::warning(this, MSG_ERROR, tr("Could not convert the clipboard's list: ") + e.what());
    }

    if (ok)
    {
        sendingHandler->sendFiles({ tempFilePath }, LINK_RAM);
        while (guiSend) {
            guiDelay(10);
        }
    }

    QFile::remove(tempFilePath);
    ui->buttonClipboardListToL1->setEnabled(true);
}

// ------------------------------------------------
// Autotester things
// ------------------------------------------------

void MainWindow::autotesterErr(int errCode) {
    QString errMsg;
    switch (errCode) {
        case 0:
            return; // no error
        case -1:
            errMsg = tr("Error. No config loaded");
            break;
        case 1:
            errMsg = tr("Error. Couldn't follow the test sequence defined in the configuration");
            break;
        default:
            errMsg = tr("Error. Unknown one - wat?");
            break;
    }
    QMessageBox::warning(this, MSG_ERROR, errMsg);
}


int MainWindow::autotesterOpen(const QString& jsonPath) {
    if (jsonPath.length() == 0) {
        QMessageBox::warning(this, MSG_ERROR, tr("Please choose a json file or type its path."));
        return 1;
    }
    std::string jsonContents;
    std::ifstream ifs(jsonPath.toStdString());

    if (ifs.good()) {
        const std::string absJsonDirPath = QDir::toNativeSeparators(QFileInfo(jsonPath).absoluteDir().path()).toStdString();
        // TODO: fix me (don't use chdir, or at the very least, go back to the previous path afterwards)
        if (chdir(absJsonDirPath.c_str()) != 0) {
            QMessageBox::warning(this, MSG_ERROR, tr("Couldn't go to where the JSON file is."));
            return 0;
        }
        std::getline(ifs, jsonContents, '\0');
        if (!ifs.eof()) {
            QMessageBox::critical(this, MSG_ERROR, tr("Couldn't read JSON file."));
            return 0;
        }
    } else {
        QMessageBox::critical(this, MSG_ERROR, tr("Unable to open the file."));
        return 1;
    }

    autotester::ignoreROMfield = true;
    autotester::debugMode = false;
    if (autotester::loadJSONConfig(jsonContents))
    {
        ui->JSONconfigPath->setText(jsonPath);
        ui->buttonLaunchTest->setEnabled(true);
        std::cout << jsonPath.toStdString() << " loaded and verified. " << autotester::config.hashes.size() << " unique tests found." << std::endl;
    } else {
        QMessageBox::critical(this, MSG_ERROR, tr("See the test config file format and make sure values are correct and referenced files are there."));
        return 1;
    }
    return 0;
}

void MainWindow::autotesterLoad() {
    QFileDialog dialog(this);
    int good;

    ui->buttonLaunchTest->setEnabled(false);

    dialog.setDirectory(m_dir);
    dialog.setFileMode(QFileDialog::ExistingFile);
    dialog.setNameFilter(tr("JSON config (*.json)"));

    good = dialog.exec();
    m_dir.setPath(dialog.directory().absolutePath());

    if (!good) {
        return;
    }

    QStringList selected = dialog.selectedFiles();
    autotesterOpen(selected.first());
}

void MainWindow::autotesterReload() {
    autotesterOpen(ui->JSONconfigPath->text());
}

void MainWindow::autotesterLaunch() {
    if (m_autotesterState != AutotesterState::Idle) {
        return;
    }
    if (!autotester::configLoaded) {
        autotesterErr(-1);
        return;
    }

    autotesterSetBusy(true);
    if (ui->checkBoxTestReloadROM->isChecked()) {
        emuLoad(EMU_DATA_ROM);
        m_autotesterState = AutotesterState::Reloading;
        return;
    }

    if (ui->checkBoxTestReset->isChecked()) {
        resetEmu();
        guiDelay(4000);
    }

    autotesterRun();
}

void MainWindow::autotesterSetBusy(bool busy) {
    m_autotesterState = busy ? AutotesterState::Running : AutotesterState::Idle;
    ui->buttonLaunchTest->setEnabled(!busy && autotester::configLoaded);
    ui->buttonOpenJSONconfig->setEnabled(!busy);
    ui->buttonReloadJSONconfig->setEnabled(!busy);
    ui->checkBoxTestReloadROM->setEnabled(!busy);
    ui->checkBoxTestReset->setEnabled(!busy && !ui->checkBoxTestReloadROM->isChecked());
    ui->checkBoxTestClear->setEnabled(!busy);
}

void MainWindow::autotesterRun() {
    m_autotesterState = AutotesterState::Running;

    if (ui->checkBoxTestClear->isChecked()) {
        sendEmuKey(CE_KEY_CLEAR);
    }

    QStringList filesList;
    for (const auto &file : autotester::config.transfer_files) {
        filesList << QString::fromStdString(file);
    }

    sendingHandler->sendFiles(filesList, LINK_FILE);
    while (guiSend) {
        guiDelay(10);
    }

    // Follow the sequence
    emu.test(ui->JSONconfigPath->text(), true);
}

void MainWindow::autotesterTested(int status) {
    autotesterErr(status);
    if (!opts.suppressTestDialog) {
        QMessageBox::information(this, tr("Test results"), QString(tr("Out of %2 tests attempted:\n%4 passed\n%6 failed")).arg(QString::number(autotester::hashesTested), QString::number(autotester::hashesPassed), QString::number(autotester::hashesFailed)));
    }
    autotesterSetBusy(false);
}

void MainWindow::autotesterUpdatePresets(int comboBoxIndex) {
    // The order matters, here! (See the combobox in the GUI)
    static const std::pair<unsigned int, unsigned int> mapIdConsts[] = {
        std::make_pair(autotester::hash_consts.at("vram_start"),     autotester::hash_consts.at("vram_16_size")),
        std::make_pair(autotester::hash_consts.at("vram_start"),     autotester::hash_consts.at("vram_8_size")),
        std::make_pair(autotester::hash_consts.at("vram2_start"),    autotester::hash_consts.at("vram_8_size")),
        std::make_pair(autotester::hash_consts.at("textShadow"),     autotester::hash_consts.at("textShadow_size")),
        std::make_pair(autotester::hash_consts.at("cmdShadow"),      autotester::hash_consts.at("cmdShadow_size")),
        std::make_pair(autotester::hash_consts.at("pixelShadow"),    autotester::hash_consts.at("pixelShadow_size")),
        std::make_pair(autotester::hash_consts.at("pixelShadow2"),   autotester::hash_consts.at("pixelShadow2_size")),
        std::make_pair(autotester::hash_consts.at("cmdPixelShadow"), autotester::hash_consts.at("cmdPixelShadow_size")),
        std::make_pair(autotester::hash_consts.at("plotSScreen"),    autotester::hash_consts.at("plotSScreen_size")),
        std::make_pair(autotester::hash_consts.at("saveSScreen"),    autotester::hash_consts.at("saveSScreen_size")),
        std::make_pair(autotester::hash_consts.at("lcdPalette"),     autotester::hash_consts.at("lcdPalette_size")),
        std::make_pair(autotester::hash_consts.at("cursorImage"),    autotester::hash_consts.at("cursorImage_size")),
        std::make_pair(autotester::hash_consts.at("ram_start"),      autotester::hash_consts.at("ram_size"))
    };
    if (comboBoxIndex >= 1 && comboBoxIndex <= static_cast<int>((sizeof(mapIdConsts)/sizeof(mapIdConsts[0])))) {
        char buf[10] = {0};
        snprintf(buf, sizeof(buf), "0x%X", mapIdConsts[comboBoxIndex-1].first);
        ui->startCRC->setText(buf);
        snprintf(buf, sizeof(buf), "0x%X", mapIdConsts[comboBoxIndex-1].second);
        ui->sizeCRC->setText(buf);
        autotesterRefreshCRC();
    }
}

void MainWindow::autotesterRefreshCRC() {
    QLineEdit *startCRC = ui->startCRC;
    QLineEdit *sizeCRC = ui->sizeCRC;

    startCRC->setText(startCRC->text().trimmed());
    sizeCRC->setText(sizeCRC->text().trimmed());

    if (startCRC->text().isEmpty() || sizeCRC->text().isEmpty()) {
        QMessageBox::critical(this, MSG_ERROR, tr("Make sure you have entered a valid start/size pair or preset."));
        return;
    }

    // Get GUI values
    bool ok1, ok2; // catch conversion issues
    uint32_t tmp_start = startCRC->text().toUInt(&ok1, 0);
    int32_t  crc_size  = sizeCRC->text().toInt(&ok2, 0);
    if (!ok1 || !ok2) {
        QMessageBox::critical(this, MSG_ERROR, tr("Could not convert those values into numbers"));
        return;
    }

    // Get real start pointer
    void* start = virt_mem_dup(tmp_start, crc_size);
    if (!start) {
        QMessageBox::critical(this, MSG_ERROR, tr("Could not retrieve this memory chunk"));
        return;
    }

    // Compute and display CRC
    ui->valueCRC->setText(int2hex(crc32(start, static_cast<size_t>(crc_size)), 8));
    ui->valueCRC->repaint();
    free(start);
}

void MainWindow::resetEmu() {
    emitLuaEvent("reset", [](sol::table &payload) { payload["phase"] = "requested"; });
    guiReset = true;

    if (guiReceive) {
        varToggle();
    }
    if (guiDebugBasic) {
        debugBasic(false);
    }
    if (guiDebug) {
        debugToggle();
    }

    emu.reset();
}

void MainWindow::emuCheck(emu_state_t state, emu_data_t type) {
    /* don't need to do anything if just loading ram */
    if (type == EMU_DATA_RAM && state == EMU_STATE_VALID) {
        guiEmuValid = true;
        return;
    }

    /* verify emulation state */
    switch (state) {
        case EMU_STATE_VALID:
            break;
        case EMU_STATE_NOT_A_CE:
            if (QMessageBox::Yes == QMessageBox::question(this, MSG_WARNING, tr("Image does not appear to be from a CE. Do you want to attempt to load it anyway? "
                                                          "This may cause instability."), QMessageBox::Yes|QMessageBox::No)) {
                state = EMU_STATE_VALID;
            }
            break;
        case EMU_STATE_INVALID:
            if (type == EMU_DATA_IMAGE) {
                console(QStringLiteral("[CEmu] Failed loading image, falling back to ROM.\n"), EmuThread::ConsoleErr);
                emu.load(EMU_DATA_ROM, m_pathRom);
            }
            break;
    }

    if (state == EMU_STATE_VALID) {
        ui->lcd->setMain();
        const bool is83 = get_device_type() == TI83PCE;
        setKeypadColor(m_config->value(SETTING_KEYPAD_COLOR, is83 ? KEYPAD_WHITE : KEYPAD_BLACK).toUInt());
        for (const auto &dock : findChildren<DockWidget*>()) {
            if (dock->windowTitle() == TXT_VISUALIZER_DOCK) {
                static_cast<VisualizerWidget*>(dock->widget())->forceUpdate();
            }
        }
        if (!m_pathArmRom.isEmpty()) {
            loadArmRomOverride(m_pathArmRom);
        }
        if (m_autotesterState == AutotesterState::Reloading && type == EMU_DATA_ROM) {
            m_autotesterState = AutotesterState::Booting;
            emu.prepareAutotest();
        }
        emu.start();
        guiEmuValid = true;
        emitLuaEvent("loaded", [type](sol::table &payload) {
            payload["type"] = static_cast<int>(type);
            payload["deviceType"] = static_cast<int>(get_device_type());
        });
    }

    if (m_autotesterState == AutotesterState::Reloading) {
        // A failed ROM reload must never continue with the test sequence.
        autotesterSetBusy(false);
    }

    guiReset = false;
}

void MainWindow::emuLoad(emu_data_t type) {
    if (m_autotesterState == AutotesterState::Reloading ||
        m_autotesterState == AutotesterState::Booting) {
        autotesterSetBusy(false);
    }
    guiEmuValid = false;
    QString path;

    if (guiReceive) {
        varToggle();
    }
    if (guiDebugBasic) {
        debugBasic(false);
    }
    if (guiDebug) {
        debugToggle();
    }

    switch (type) {
        case EMU_DATA_ROM:
            path = m_pathRom;
            break;
        case EMU_DATA_IMAGE:
            path = m_pathImage;
            break;
        case EMU_DATA_RAM:
            path = m_pathRam;
            break;
    }

    emu.load(type, path);
}

void MainWindow::disasmLine(bool prepend) {
    QString line;
    QTextCursor cursor = m_disasm->textCursor();
    cursor.movePosition(prepend ? QTextCursor::Start : QTextCursor::End);

    disasm.base = disasm.next;

    disasm.highlight.watchR = false;
    disasm.highlight.watchW = false;
    disasm.highlight.breakP = false;
    disasm.highlight.pc = false;

    disasm.instr.data.clear();
    disasm.instr.opcode.clear();
    disasm.instr.operands.clear();
    disasm.instr.size = 0;

    const auto address = static_cast<uint32_t>(disasm.base);
    const auto *function = DebugSymbols::functionAt(disasm.functions, address);
    auto range = disasm.map.equal_range(address);
    for (auto sit = range.first; sit != range.second; sit++) {
        if (disasm.base >= 512 || sit->second[0] == '_') {
            QString label = QString::fromStdString(sit->second);
            if (function && function->address == address && function->name == label) {
                label += QStringLiteral(" (%1 B)").arg(function->functionSize);
            }
            line = QStringLiteral("%1  %2:").arg(disasm.addr ? int2hex(address, 6) : QString(), label);

            if (!prepend && !cursor.atStart()) {
                cursor.insertBlock();
            }
            cursor.insertText(line);
            if (prepend && !cursor.atEnd()) {
                cursor.insertBlock();
            }
        }
    }

    disasmGet();
    line = QString(QStringLiteral("%1 %2%3%4 %5  %6%7"))
                   .arg(disasm.addr ? int2hex(static_cast<uint32_t>(disasm.base), 6) : QString(),
                        disasm.highlight.watchR ? QStringLiteral("R") : QStringLiteral(" "),
                        disasm.highlight.watchW ? QStringLiteral("W") : QStringLiteral(" "),
                        disasm.highlight.breakP ? QStringLiteral("X") : QStringLiteral(" "),
                        disasm.bytes ? QString::fromStdString(disasm.instr.data).leftJustified(12, ' ') : QStringLiteral(" "),
                        QString::fromStdString(disasm.instr.opcode),
                        QString::fromStdString(disasm.instr.operands));
    // Keep ordinary rows compact. Identify the PC and navigation destination
    // even when the start of the function has scrolled out of view.
    if (function && address != function->address &&
        (disasm.highlight.pc || disasm.base == m_disasmAddr)) {
        line += QStringLiteral("  ; %1 (%2 B)").arg(function->location(address)).arg(function->functionSize);
    }

    if (!prepend && !cursor.atStart()) {
        cursor.insertBlock();
    }
    cursor.insertText(line);
    if (prepend && !cursor.atEnd()) {
        cursor.insertBlock();
    }

    if (!m_disasmOffsetSet && disasm.next > m_disasmAddr) {
        m_disasmOffsetSet = true;
        m_disasmOffset = cursor;
        m_disasmOffset.movePosition(QTextCursor::StartOfLine);
    }

    if (disasm.highlight.pc == true) {
        m_disasm->addHighlight(QColor{Qt::blue}.lighter(180), QColor(Qt::blue).darker(160));
    }
}

void MainWindow::contextDisasm(const QPoint &posa) {
    m_disasm->setTextCursor(m_disasm->cursorForPosition(posa));
    QPoint globalPos = m_disasm->mapToGlobal(posa);
    QString addrStr = m_disasm->getSelectedAddr();
    uint32_t addr = static_cast<uint32_t>(hex2int(addrStr));

    QMenu menu;
    QAction *backAct = menu.addAction(tr("Back"));
    QAction *fwdAct = menu.addAction(tr("Forward"));
    backAct->setEnabled(m_disasmNavIndex > 0);
    fwdAct->setEnabled(m_disasmNavIndex >= 0 && m_disasmNavIndex + 1 < m_disasmNav.size());
    menu.addSeparator();
    QAction *runUntil = menu.addAction(ACTION_RUN_UNTIL);
    menu.addSeparator();
    QAction *toggleBreak = menu.addAction(ACTION_TOGGLE_BREAK);
    QAction *toggleRead = menu.addAction(ACTION_TOGGLE_READ);
    QAction *toggleWrite = menu.addAction(ACTION_TOGGLE_WRITE);
    QAction *toggleRw = menu.addAction(ACTION_TOGGLE_RW);
    menu.addSeparator();
    QAction *gotoMem = gotoMemAction(&menu);
    QAction *setPc = menu.addAction(tr("Set PC"));

    QAction *item = menu.exec(globalPos);
    if (item == backAct) {
        navDisasmBack();
    } else if (item == fwdAct) {
        navDisasmForward();
    } else if (item == setPc) {
        ui->pcregView->setText(addrStr);
        debug_set_pc(addr);
        disasmUpdateAddr(static_cast<int>(cpu.registers.PC), true);
    } else if (item == toggleBreak) {
        breakAddGui();
        memUpdate();
    } else if (item == toggleRead) {
        watchAddGuiR();
        memUpdate();
    } else if (item == toggleWrite) {
        watchAddGuiW();
        memUpdate();
    } else if (item == toggleRw) {
        watchAddGuiRW();
        memUpdate();
    } else if (item == runUntil) {
        m_runUntilAddr = addr;
        debugToggle();
        debugStep(DBG_RUN_UNTIL);
    } else if (item == gotoMem) {
        gotoMemAddr(addr);
    }
}

void MainWindow::varLaunch(const calc_var_t *prgm) {
    keypadBridge->releaseAll();
    ui->lcd->setFocus();
    guiDelay(50);

    sendEmuKey(CE_KEY_CLEAR);
    if (calc_var_is_asmprog(prgm)) {
        sendEmuKey(CE_KEY_ASM);
    }
    sendEmuKey(CE_KEY_PRGM);
    for (const uint8_t *c = prgm->name; *c; c++) {
        sendEmuLetterKey(static_cast<char>(*c)); // type program name
    }
    sendEmuKey(CE_KEY_ENTER);
    ui->lcd->setFocus();
}

void MainWindow::contextVars(const QPoint& posa) {
    QModelIndex nameIndex = ui->emuVarView->indexAt(posa);
    nameIndex = nameIndex.sibling(nameIndex.row(), VarTableModel::VAR_NAME_COL);
    if (!nameIndex.isValid()) {
        return;
    }

    const calc_var_t var = nameIndex.data(Qt::UserRole).value<calc_var_t>();
    const QPersistentModelIndex sourceIndex = m_varTableSortFilterModel->mapToSource(nameIndex);

    QMenu contextMenu;
    QAction *launch = contextMenu.addAction(tr("Launch program"));
    launch->setVisible(calc_var_is_prog(&var) && !calc_var_is_internal(&var));
    contextMenu.addSeparator();
    QAction *setAlias = contextMenu.addAction(tr("Set alias…"));
    QAction *clearAlias = contextMenu.addAction(tr("Clear alias"));
    clearAlias->setEnabled(!m_varTableModel->alias(sourceIndex).isEmpty());
    QAction *watchChange = contextMenu.addAction(tr("Break on BASIC value change"));
    watchChange->setCheckable(true);
    watchChange->setChecked(m_varTableModel->isWatched(sourceIndex));

    QAction *selectedItem = contextMenu.exec(ui->emuVarView->mapToGlobal(posa));
    if (selectedItem == launch) {
        varLaunch(&var);
    } else if (selectedItem == setAlias) {
        bool accepted = false;
        const QString alias = QInputDialog::getText(
            this, tr("Variable alias"), tr("Alias for %1:").arg(nameIndex.data().toString()),
            QLineEdit::Normal, m_varTableModel->alias(sourceIndex), &accepted);
        if (accepted) {
            m_varTableModel->setAlias(sourceIndex, alias);
        }
    } else if (selectedItem == clearAlias) {
        m_varTableModel->setAlias(sourceIndex, QString());
    } else if (selectedItem == watchChange) {
        m_varTableModel->setWatched(sourceIndex, !m_varTableModel->isWatched(sourceIndex));
    }
}

void MainWindow::contextConsole(const QPoint &posa) {
    bool ok = true;

    QPoint globalp = ui->console->mapToGlobal(posa);
    QTextCursor cursor = ui->console->cursorForPosition(posa);
    ui->console->setTextCursor(cursor);
    cursor.select(QTextCursor::WordUnderCursor);

    QString equ = getAddressOfEquate(cursor.selectedText().toUpper().toStdString());
    uint32_t address;

    if (!equ.isEmpty()) {
        address = static_cast<uint32_t>(hex2int(equ));
    } else {
        address = cursor.selectedText().toUInt(&ok, 16);
    }

    if (ok) {
        ui->console->setTextCursor(cursor);

        QMenu menu;
        QAction *gotoMem = gotoMemAction(&menu);
        QAction *gotoDisasm = gotoDisasmAction(&menu);
        menu.addSeparator();
        QAction *toggleBreak = menu.addAction(ACTION_TOGGLE_BREAK);
        QAction *toggleRead = menu.addAction(ACTION_TOGGLE_READ);
        QAction *toggleWrite = menu.addAction(ACTION_TOGGLE_WRITE);
        QAction *toggleRw = menu.addAction(ACTION_TOGGLE_RW);

        QAction *item = menu.exec(globalp);
        if (item) {
            if (item == gotoMem) {
                debugForce();
                gotoMemAddr(address);
            } else if (item == gotoDisasm) {
                debugForce();
                gotoDisasmAddr(address);
            } else if (item == toggleBreak) {
                breakAdd(breakNextLabel(), address, true, true, false);
            } else if (item == toggleRead) {
                watchAdd(watchNextLabel(), address, address, DBG_MASK_READ, true, false);
            } else if (item == toggleWrite) {
                watchAdd(watchNextLabel(), address, address, DBG_MASK_WRITE, true, false);
            } else if (item == toggleRw) {
                watchAdd(watchNextLabel(), address, address, DBG_MASK_READ | DBG_MASK_WRITE, true, false);
            }
            memDocksUpdate();
        }
    }
}

// ------------------------------------------------
// USB devices
// ------------------------------------------------

void MainWindow::usbConnectMsd(QVariant userData) {
    emu.usbPlugDevice({
            QStringLiteral("msd"),
            userData.toString(),
        }, &MainWindow::usbUnplugCallback, this);
}

void MainWindow::usbCreateDevice(QStringList items, QVariant userData, void (MainWindow::*connectHandler)(QVariant userData)) {
    ui->usbTable->setSortingEnabled(false);
    int row = ui->usbTable->rowCount();
    ui->usbTable->setRowCount(row + 1);

    QToolButton *btnConnect = new QToolButton;
    btnConnect->setCheckable(true);
    QIcon btnIcon(QStringLiteral(":/icons/resources/icons/disconnect.png"));
    btnIcon.addFile(QStringLiteral(":/icons/resources/icons/connect.png"), {}, QIcon::Normal, QIcon::On);
    btnConnect->setIcon(btnIcon);
    connect(btnConnect, &QToolButton::clicked, [this, userData, connectHandler](bool checked) {
        if (checked)
            (this->*connectHandler)(userData);
        else
            emu.usbPlugDevice();
    });
    m_usbConnectGroup->addButton(btnConnect);
    connect(btnConnect, &QAbstractButton::pressed, this, &MainWindow::semiExclusiveButtonPressed);
    ui->usbTable->setCellWidget(row, USB_CONNECT, btnConnect);

    QTableWidgetItem *item = new QTableWidgetItem;
    item->setData(Qt::UserRole, userData);
    ui->usbTable->setItem(row, USB_CONNECT, item);

    for (int col = 1; col != USB_COLUMNS; ++col) {
        item = new QTableWidgetItem(items.value(col - 1));
        if (item->text().simplified().trimmed().isEmpty()) {
            item->setText(QStringLiteral("N/A"));
            item->setForeground(Qt::darkGray);
        }
        item->setFlags(item->flags() & ~Qt::ItemIsEditable);
        ui->usbTable->setItem(row, col, item);
    }

    ui->usbTable->setSortingEnabled(true);
    ui->usbTable->resizeColumnsToContents();
}

void MainWindow::usbUnplugged() const {
    if (QAbstractButton *button = m_usbConnectGroup->checkedButton()) {
        m_usbConnectGroup->setExclusive(false);
        button->setChecked(false);
    }
}

bool MainWindow::usbUnplugCallback(void *context, [[maybe_unused]] int value, [[maybe_unused]] int total) {
    emit static_cast<MainWindow *>(context)->usbUnplug();
    return false;
}

#ifdef LIBUSB_SUPPORT

LibusbEventThread::LibusbEventThread(libusb_context *usbContext, QObject *parent)
    : QThread{parent}
    , m_usbContext{usbContext} {
}

void LibusbEventThread::run() {
    while (!isInterruptionRequested()) {
        libusb_handle_events(m_usbContext);
    }
}

void MainWindow::usbConnectPhysical(QVariant userData) {
    libusb_device *device = userData.value<libusb_device *>();
    emu.usbPlugDevice({
            QStringLiteral("physical"),
            QStringLiteral("%0#%1")
            .arg(libusb_get_bus_number(device))
            .arg(libusb_get_device_address(device))
        }, &MainWindow::usbUnplugCallback, this);
}

int LIBUSB_CALL MainWindow::usbHotplugCallback([[maybe_unused]] libusb_context *context,
                                               libusb_device *device,
                                               libusb_hotplug_event event, void *userData) {
    if (event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED ||
        event == LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT) {
        emit static_cast<MainWindow *>(userData)->
            usbHotplug(device, event == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED);
    }
    return 0;
}

void MainWindow::usbUpdate(libusb_device *device, bool attached) {
    int row;
    for (row = 0; row != ui->usbTable->rowCount(); ++row) {
        if (ui->usbTable->item(row, USB_CONNECT)->data(Qt::UserRole).value<libusb_device *>() == device) {
            break;
        }
    }
    if (attached) {
        if (row != ui->usbTable->rowCount()) {
            return;
        }

        libusb_device_handle *handle;
        if (libusb_open(device, &handle)) {
            return;
        }

        libusb_device_descriptor desc;
        libusb_get_device_descriptor(device, &desc);

        quint16 langid = 0x0409; {
            unsigned char string[1 << 8];
            int size = libusb_get_string_descriptor(handle, 0, 0, string, sizeof(string));
            for (int i = 2; i < size; i += 2) {
                quint16 cur = string[i + 1] << 8 | string[i];
                if (cur == m_usbLangId) {
                    langid = cur;
                    break;
                }
                if (i == 2 || !((cur ^ m_usbLangId) & 0x3ff)) {
                    langid = cur;
                }
            }
        }

        const auto getStringDescriptor = [=](int index) -> QString {
            if (!index) {
                return {};
            }
            char16_t string[1 << 7];
            int size = libusb_get_string_descriptor(handle, index, langid, reinterpret_cast<unsigned char *>(string), sizeof(string));
            if (size < 4) {
                return {};
            }
            string[0] = QChar::ByteOrderMark;
            return QString::fromUtf16(string, size >> 1).remove(QChar::Null);
        };
        usbCreateDevice({
                int2hex(desc.idVendor, 4),
                int2hex(desc.idProduct, 4),
                getStringDescriptor(desc.iManufacturer),
                getStringDescriptor(desc.iProduct),
                getStringDescriptor(desc.iSerialNumber),
            }, QVariant::fromValue(libusb_ref_device(device)), &MainWindow::usbConnectPhysical);
        libusb_close(handle);
    } else if (row != ui->usbTable->rowCount()) {
        if (static_cast<QAbstractButton *>(ui->usbTable->cellWidget(row, USB_CONNECT))->isChecked()) {
            emu.usbPlugDevice();
        }
        ui->usbTable->removeRow(row);
        ui->usbTable->resizeColumnsToContents();
        libusb_unref_device(device);
    }
}

#endif

void MainWindow::usbCreateMsd() {
    QString path = QFileDialog::getOpenFileName(this, tr("Select image"),
                                                m_dir.absolutePath(), tr("All files (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    usbCreateDevice({
            QStringLiteral("CE3C"),
            QStringLiteral("0801"),
            QStringLiteral("CEmu"),
            QStringLiteral("Virtual Flash Drive"),
            QFileInfo(path).fileName(),
        }, path, &MainWindow::usbConnectMsd);
}

void MainWindow::usbRefresh() {
#ifdef LIBUSB_SUPPORT
    for (int row = 0; row != ui->usbTable->rowCount(); ++row) {
        if (libusb_device *device = ui->usbTable->item(row, USB_CONNECT)->data(Qt::UserRole).value<libusb_device *>()) {
            libusb_unref_device(device);
            if (static_cast<QAbstractButton *>(ui->usbTable->cellWidget(row, USB_CONNECT))->isChecked()) {
                emu.usbPlugDevice();
            }
            ui->usbTable->removeRow(row--);
        }
    }
    libusb_device **devices;
    if (!m_usbContext || libusb_get_device_list(m_usbContext, &devices) < 0) {
        return;
    }
    for (libusb_device **device = devices; device && *device; device++) {
        usbUpdate(*device);
    }
    libusb_free_device_list(devices, false);
#endif
}

// ------------------------------------------------
// GUI IPC things
// ------------------------------------------------

MainWindow::IpcSetupResult MainWindow::ipcSetup() {
    // start the main communictions
    switch (com.ipcSetup(opts.idString, opts.pidString)) {
        case InterCom::SetupResult::LocalServer:
            if (opts.ipcOnly) {
                com.idClose();
                fprintf(stderr, "[CEmu] IPC target '%s' is not running.\n",
                        opts.idString.toUtf8().constData());
                return IpcSetupResult::Error;
            }
            return IpcSetupResult::LocalServer;
        case InterCom::SetupResult::RemoteServer:
            break;
        case InterCom::SetupResult::Error:
            fprintf(stderr, "[CEmu] Failed to initialize IPC for '%s'.\n",
                    opts.idString.toUtf8().constData());
            return IpcSetupResult::Error;
    }

    // if failure, then send a command to the other process with the command options
    QByteArray byteArray;
    QDataStream stream(&byteArray, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_5_5);
    unsigned int type = IPC_CLI;

    stream << type
           << opts.useUnthrottled
           << opts.suppressTestDialog
           << opts.deforceReset
           << opts.forceReloadRom
           << opts.romFile
           << opts.autotesterFile
           << opts.imageFile
           << opts.sendFiles
           << opts.sendArchFiles
           << opts.sendRAMFiles
           << opts.restoreOnOpen
           << opts.speed
           << opts.launchPrgm
           << opts.screenshotFile
           << opts.keySequence
           << opts.usbDevice
           << opts.luaScripts;

    // A live PID does not guarantee that it belongs to CEmu. If the endpoint is
    // unreachable, recover the ID under a cross-platform lock. Another process
    // may win that recovery race, in which case retry its newly published endpoint.
    for (int attempt = 0; attempt < 3; ++attempt) {
        if (com.send(byteArray)) {
            return IpcSetupResult::CommandDelivered;
        }
        if (opts.ipcOnly) {
            break;
        }
        switch (com.recover(opts.pidString)) {
            case InterCom::SetupResult::LocalServer:
                return IpcSetupResult::LocalServer;
            case InterCom::SetupResult::RemoteServer:
                break;
            case InterCom::SetupResult::Error:
                fprintf(stderr, "[CEmu] Failed to recover IPC for '%s'.\n",
                        opts.idString.toUtf8().constData());
                return IpcSetupResult::Error;
        }
    }
    fprintf(stderr, "[CEmu] Failed to deliver IPC command to '%s'.\n",
            opts.idString.toUtf8().constData());
    return IpcSetupResult::Error;
}

void MainWindow::ipcCli(QDataStream &stream) {
    console(QStringLiteral("[CEmu] Received IPC: command line options\n"));
    CEmuOpts o;

    stream >> o.useUnthrottled
           >> o.suppressTestDialog
           >> o.deforceReset
           >> o.forceReloadRom
           >> o.romFile
           >> o.autotesterFile
           >> o.imageFile
           >> o.sendFiles
           >> o.sendArchFiles
           >> o.sendRAMFiles
           >> o.restoreOnOpen
           >> o.speed
           >> o.launchPrgm
           >> o.screenshotFile
           >> o.keySequence
           >> o.usbDevice
           >> o.luaScripts;

    opts.suppressTestDialog = o.suppressTestDialog;
    optLoadFiles(o);
    optUsb(o);
    optSend(o);
    if (o.speed != -1) {
        setEmuSpeed(o.speed);
    }
    if (!o.screenshotFile.isEmpty()) {
        ui->lcd->getImage().save(o.screenshotFile, "PNG", 0);
    }
}

void MainWindow::ipcCloseConnected() {
    QString idPath = configPath + "/id/";
    QDir dir(idPath);
    QStringList clients = dir.entryList(QDir::Filter::Files);
    int delay = 100;

    foreach (const QString &id, clients) {
        QFile file(idPath + id);
        if (file.open(QIODevice::ReadOnly)) {
            QTextStream stream(&file);
            QString pid = stream.readLine();
            if (!isProcRunning(static_cast<pid_t>(pid.toLongLong()))) {
                file.close();
                file.remove();
                continue;
            } else {
                if (opts.pidString != pid) {
                    QByteArray byteArray;
                    QDataStream dataStream(&byteArray, QIODevice::WriteOnly);
                    dataStream.setVersion(QDataStream::Qt_5_5);
                    unsigned int type = IPC_CLOSE;
                    stream << type;

                    com.clientSetup(pid);
                    com.send(byteArray);
                    delay += 100;
                }
            }
        }
        file.close();
    }

    // wait for the settings to be written by the other processes
    guiDelay(delay);
}

void MainWindow::ipcReceived() {
    QByteArray byteArray(com.getData());

    QDataStream stream(byteArray);
    stream.setVersion(QDataStream::Qt_5_5);
    unsigned int type;

    stream >> type;

    switch (type) {
        case IPC_CLI:
           if (m_setup) {
               show();
               raise();
           }
           ipcCli(stream);
           break;
        case IPC_CLOSE:
            close();
            break;
        default:
           console(QStringLiteral("[CEmu] IPC Unknown\n"), EmuThread::ConsoleErr);
           break;
    }
}

void MainWindow::ipcSetId() {
    bool ok = true;
    QString text = QInputDialog::getText(this, tr("CEmu Change ID"), tr("New ID:"), QLineEdit::Normal, opts.idString, &ok);
    if (ok && !text.isEmpty() && text != opts.idString) {
        if (!InterCom::idOpen(text)) {
            com.idClose();
            if (com.ipcSetup(opts.idString = text, opts.pidString) == InterCom::SetupResult::LocalServer) {
                console(QStringLiteral("[CEmu] Initialized Server [") + opts.idString + QStringLiteral(" | ") + com.getServerName() + QStringLiteral("]\n"));
                setWindowTitle(QStringLiteral("CEmu | ") + opts.idString);
            }
        }
    }
}

void MainWindow::ipcSpawn() {
    QStringList arguments;
    arguments << QStringLiteral("--id") << randomString(15);

    QProcess *myProcess = new QProcess(this);
    myProcess->startDetached(execPath, arguments);
}

void MainWindow::stateAddNew() {
    QString name = randomString(6);
    QString path = QDir::cleanPath(QFileInfo(m_config->fileName()).absoluteDir().absolutePath() + QStringLiteral("/") + name + QStringLiteral(".ce"));
    stateAdd(name, path);
}

void MainWindow::stateAdd(QString &name, QString &path) {
    const int row = ui->slotView->rowCount();
    ui->slotView->setSortingEnabled(false);

    QToolButton *btnLoad   = new QToolButton();
    QToolButton *btnSave   = new QToolButton();
    QToolButton *btnEdit   = new QToolButton();
    QToolButton *btnRemove = new QToolButton();

    btnLoad->setIcon(m_iconLoad);
    btnSave->setIcon(m_iconSave);
    btnEdit->setIcon(m_iconEdit);
    btnRemove->setIcon(m_iconRemove);

    connect(btnRemove, &QToolButton::clicked, this, &MainWindow::stateRemove);
    connect(btnLoad, &QToolButton::clicked, this, &MainWindow::stateLoad);
    connect(btnSave, &QToolButton::clicked, this, &MainWindow::stateSave);
    connect(btnEdit, &QToolButton::clicked, this, &MainWindow::stateEdit);

    QTableWidgetItem *itemName   = new QTableWidgetItem(name);
    QTableWidgetItem *itemLoad   = new QTableWidgetItem();
    QTableWidgetItem *itemSave   = new QTableWidgetItem();
    QTableWidgetItem *itemEdit   = new QTableWidgetItem();
    QTableWidgetItem *itemRemove = new QTableWidgetItem();

    itemEdit->setData(Qt::UserRole, path);
    stateToPath(itemEdit->data(Qt::UserRole).toString());

    ui->slotView->setRowCount(row + 1);
    ui->slotView->setItem(row, SLOT_NAME_COL, itemName);
    ui->slotView->setItem(row, SLOT_LOAD_COL, itemLoad);
    ui->slotView->setItem(row, SLOT_SAVE_COL, itemSave);
    ui->slotView->setItem(row, SLOT_EDIT_COL, itemEdit);
    ui->slotView->setItem(row, SLOT_REMOVE_COL, itemRemove);

    ui->slotView->setCellWidget(row, SLOT_LOAD_COL, btnLoad);
    ui->slotView->setCellWidget(row, SLOT_SAVE_COL, btnSave);
    ui->slotView->setCellWidget(row, SLOT_EDIT_COL, btnEdit);
    ui->slotView->setCellWidget(row, SLOT_REMOVE_COL, btnRemove);

    ui->slotView->setCurrentCell(row, SLOT_NAME_COL);

    stateSaveInfo();

    ui->slotView->setVisible(false);
    ui->slotView->resizeColumnsToContents();
    ui->slotView->setVisible(true);
    ui->slotView->setSortingEnabled(true);
}

int MainWindow::stateGet(QObject *obj, int col) const {
    int row;

    for (row = 0; row < ui->slotView->rowCount(); row++){
        if (obj == ui->slotView->cellWidget(row, col)) {
            break;
        }
    }

    return row;
}

void MainWindow::stateEdit() {
    bool ok;
    int row = stateGet(sender(), SLOT_EDIT_COL);
    QString old = ui->slotView->item(row, SLOT_EDIT_COL)->data(Qt::UserRole).toString();
    QString path = QInputDialog::getText(this, tr("Enter image path"), Q_NULLPTR, QLineEdit::Normal, old, &ok);
    if (ok && !path.isEmpty()) {
        QFile(old).rename(path);
        ui->slotView->item(row, SLOT_EDIT_COL)->setData(Qt::UserRole, path);
    }
}

void MainWindow::stateRemove() {
    int row = stateGet(sender(), SLOT_REMOVE_COL);
    QFile(ui->slotView->item(row, SLOT_EDIT_COL)->data(Qt::UserRole).toString()).remove();
    ui->slotView->removeRow(row);
}

void MainWindow::stateSave() {
    int row = stateGet(sender(), SLOT_SAVE_COL);
    QString path = ui->slotView->item(row, SLOT_EDIT_COL)->data(Qt::UserRole).toString();
    stateToPath(path);
}

void MainWindow::stateLoad() {
    int row = stateGet(sender(), SLOT_LOAD_COL);
    QString path = ui->slotView->item(row, SLOT_EDIT_COL)->data(Qt::UserRole).toString();
    stateFromPath(path);
}

const char *MainWindow::m_varExtensions[] = {
        "8xn",  // 00
        "8xl",
        "8xm",
        "8xy",
        "8xs",
        "8xp",
        "8xp",
        "8ci",
        "8xd",  // 08
        "",
        "",
        "8xw",  // 0B
        "8xc",
        "8xl",  // 0D
        "",
        "8xw",  // 0F
        "8xz",  // 10
        "8xt",  // 11
        "",
        "",
        "",
        "8xv",  // 15
        "",
        "8cg",  // 17
        "8xn",  // 18
        "",
        "8ca",  // 1A
        "8xc",
        "8xn",
        "8xc",
        "8xc",
        "8xc",
        "8xn",
        "8xn",  // 21
        "",
        "8pu",  // 23
        "8ek",  // 24
        "",
        "",
        "",
        "",
    };
