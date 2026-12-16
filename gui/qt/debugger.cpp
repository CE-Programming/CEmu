#include "mainwindow.h"
#include "ui_mainwindow.h"
#include "dockwidget.h"
#include "utils.h"
#include "visualizerwidget.h"
#include "lcddebugwidget.h"
#include "tivars_lib_cpp/tivars_lib_cpp.hpp"
#include "../../core/asic.h"
#include "../../core/cpu.h"
#include "../../core/misc.h"
#include "../../core/mem.h"
#include "../../core/cert.h"
#include "../../core/interrupt.h"
#include "../../core/keypad.h"
#include "../../core/control.h"
#include "../../core/flash.h"
#include "../../core/lcd.h"
#include "../../core/panel.h"
#include "../../core/backlight.h"
#include "../../core/timers.h"
#include "../../core/usb/usb.h"
#include "../../core/realclock.h"
#include "../../core/sha256.h"
#include "../../core/schedule.h"
#include "gotodialog.h"

#include <QtWidgets/QToolTip>
#include <QtCore/QFileInfo>
#include <QtCore/QHash>
#include <QtCore/QStringList>
#include <QtCore/QRegularExpression>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QVBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QScrollBar>
#include <QtNetwork/QNetworkReply>
#include <QtGui/QClipboard>
#include <QtGui/QWindow>
#include <QtGui/QScreen>
#include <algorithm>
#include <array>
#include <ranges>

#ifdef _MSC_VER
    #include <direct.h>
    #define chdir _chdir
#else
    #include <unistd.h>
#endif

using namespace Qt::StringLiterals;

const QString MainWindow::DEBUG_UNSET_ADDR = QStringLiteral("XXXXXX");
const QString MainWindow::DEBUG_UNSET_PORT = QStringLiteral("XXXX");

namespace {
    constexpr int WatchHitBaselineRole = Qt::UserRole;
    constexpr int WatchHitAddressRole = Qt::UserRole + 1;

    // Register name lookup for watchpoint UI
    constexpr std::array<QLatin1String, DBG_REG_COUNT> kRegIdToName = { {
        // order must match dbg_reg_t
        "A"_L1, "F"_L1, "B"_L1, "C"_L1, "D"_L1, "E"_L1, "H"_L1, "L"_L1,
        "IXH"_L1, "IXL"_L1, "IYH"_L1, "IYL"_L1,
        "A'"_L1, "F'"_L1, "B'"_L1, "C'"_L1, "D'"_L1, "E'"_L1, "H'"_L1, "L'"_L1,
        "AF"_L1, "BC"_L1, "DE"_L1, "HL"_L1, "IX"_L1, "IY"_L1,
        "AF'"_L1, "BC'"_L1, "DE'"_L1, "HL'"_L1,
        "SPS"_L1, "SPL"_L1, "PC"_L1, "I"_L1, "R"_L1, "MBASE"_L1
    } };

    struct RegObjEntry {
        QLatin1String name;
        int id;
    };

    inline constexpr std::array<RegObjEntry, 13> kRegObjMap = { {
        {"af"_L1, DBG_REG_AF}, {"hl"_L1, DBG_REG_HL}, {"de"_L1, DBG_REG_DE}, {"bc"_L1, DBG_REG_BC},
        {"ix"_L1, DBG_REG_IX}, {"iy"_L1, DBG_REG_IY},
        {"af_"_L1, DBG_REG_AFP}, {"hl_"_L1, DBG_REG_HLP}, {"de_"_L1, DBG_REG_DEP}, {"bc_"_L1, DBG_REG_BCP},
        {"spl"_L1, DBG_REG_SPL}, {"pc"_L1, DBG_REG_PC}, {"sps"_L1, DBG_REG_SPS},
    } };

    int regIdFromObjectName(const QString &nameparam) {
        for (const auto & entry : kRegObjMap) {
            if (nameparam == entry.name) {
                return entry.id;
            }
        }
        return -1; // should never happen?
    }
}
// -----------------------------------------------
// Debugger Initialization
// -----------------------------------------------

void MainWindow::debugInit() {
    m_lcdDebug = new LcdDebugWidget(ui->tabDebug);
    ui->tabDebug->addTab(m_lcdDebug, QIcon(QStringLiteral(":/icons/resources/icons/lcd.png")), tr("LCD Controller & Driver"));

    disasmInit();

    ui->afregView->installEventFilter(this);
    ui->hlregView->installEventFilter(this);
    ui->bcregView->installEventFilter(this);
    ui->deregView->installEventFilter(this);
    ui->ixregView->installEventFilter(this);
    ui->iyregView->installEventFilter(this);
    ui->af_regView->installEventFilter(this);
    ui->hl_regView->installEventFilter(this);
    ui->bc_regView->installEventFilter(this);
    ui->de_regView->installEventFilter(this);
    ui->rregView->installEventFilter(this);
    ui->hl->installEventFilter(this);
    ui->af->installEventFilter(this);
    ui->bc->installEventFilter(this);
    ui->de->installEventFilter(this);
    ui->ix->installEventFilter(this);
    ui->iy->installEventFilter(this);
    ui->hl_->installEventFilter(this);
    ui->af_->installEventFilter(this);
    ui->bc_->installEventFilter(this);
    ui->de_->installEventFilter(this);
    ui->pc->installEventFilter(this);
    ui->spl->installEventFilter(this);

    ui->checkADLDisasm->blockSignals(true);
    ui->checkADLDisasm->setCheckState(Qt::PartiallyChecked);
    ui->checkADLDisasm->blockSignals(false);
    ui->checkADLStack->blockSignals(true);
    ui->checkADLStack->setCheckState(Qt::PartiallyChecked);
    ui->checkADLStack->blockSignals(false);

    debug_init();
}

// ------------------------------------------------
// Main Debugger things
// ------------------------------------------------

void MainWindow::debugDisable() {
    guiDebug = false;
    debugGuiState(false);
}

void MainWindow::debugEnable() {
    guiDebug = true;
    debugGuiState(true);
}

void MainWindow::debugStep(int mode) {
    if (mode == DBG_RUN_UNTIL) {
        debug_step(mode, m_runUntilAddr);
    } else if (mode == DBG_UNTIL_RET) {
        // no address needed, cpu checks for returns internally
        debug_step(mode, 0);
    } else {
        disasm.base = static_cast<int32_t>(cpu.registers.PC);
        disasmGet(true);

        m_stepCtx.active = true;
        m_stepCtx.seqNext = static_cast<uint32_t>(disasm.next);
        debug_step(mode, static_cast<uint32_t>(disasm.next));
    }
    emu.resume();
}

void MainWindow::debugImportFile(const QString &file) {
    if (file.isEmpty()) {
        return;
    }
    int i;

    // check the debug file version
    QSettings info(file, QSettings::IniFormat);
    if (info.value(QStringLiteral("version")) != VERSION_DBG) {
error:
        QMessageBox *warn = new QMessageBox;
        warn->setWindowTitle(tr("Invalid Configuration"));
        warn->setText(tr("The debugging configuration is incompatible with CEmu"));
        warn->setWindowModality(Qt::ApplicationModal);
        warn->setAttribute(Qt::WA_DeleteOnClose);
        warn->show();
        return;
    }

    // load the breakpoint information
    QStringList breakLabel = info.value(QStringLiteral("breakpoints/label")).toStringList();
    QStringList breakAddr = info.value(QStringLiteral("breakpoints/address")).toStringList();
    QStringList breakSet = info.value(QStringLiteral("breakpoints/enable")).toStringList();
    if ((breakLabel.size() + breakAddr.size() + breakSet.size()) / 3 != breakLabel.size()) {
        goto error;
    }
    for (i = 0; i < breakLabel.size(); i++) {
        breakAdd(breakLabel.at(i), static_cast<uint32_t>(hex2int(breakAddr.at(i))), breakSet.at(i) == TXT_YES, false, false);
    }

    // load the watchpoint information
    QStringList watchLabel = info.value(QStringLiteral("watchpoints/label")).toStringList();
    QStringList watchLow = info.value(QStringLiteral("watchpoints/low")).toStringList();
    QStringList watchHigh = info.value(QStringLiteral("watchpoints/high")).toStringList();
    QStringList watchR = info.value(QStringLiteral("watchpoints/read")).toStringList();
    QStringList watchW = info.value(QStringLiteral("watchpoints/write")).toStringList();
    QStringList watchC = info.value(QStringLiteral("watchpoints/count")).toStringList();
    if (watchC.isEmpty() && !watchLabel.isEmpty()) {
        watchC.fill(TXT_NO, watchLabel.size());
    }
    if (watchLow.size() != watchLabel.size() || watchHigh.size() != watchLabel.size() ||
        watchR.size() != watchLabel.size() || watchW.size() != watchLabel.size() ||
        watchC.size() != watchLabel.size()) {
        goto error;
    }
    for (i = 0; i < watchLabel.size(); i++) {
        int mask = watchC.at(i) == TXT_YES
            ? DBG_MASK_COUNT
            : (watchR.at(i) == TXT_YES ? DBG_MASK_READ : DBG_MASK_NONE) |
              (watchW.at(i) == TXT_YES ? DBG_MASK_WRITE : DBG_MASK_NONE);
        watchAdd(watchLabel.at(i), static_cast<uint32_t>(hex2int(watchLow.at(i))),
                 static_cast<uint32_t>(hex2int(watchHigh.at(i))), mask, false, false);
    }

    // load the port monitor information
    QStringList portAddr = info.value(QStringLiteral("portmonitor/address")).toStringList();
    QStringList portR = info.value(QStringLiteral("portmonitor/read")).toStringList();
    QStringList portW = info.value(QStringLiteral("portmonitor/write")).toStringList();
    QStringList portF = info.value(QStringLiteral("portmonitor/freeze")).toStringList();
    if ((portAddr.size() + portR.size() + portW.size() + portF.size()) / 4 != portAddr.size()) {
        goto error;
    }
    for (i = 0; i < portAddr.size(); i++) {
        int mask = (portR.at(i) == TXT_YES ? DBG_MASK_PORT_READ : DBG_MASK_NONE)  |
                   (portW.at(i) == TXT_YES ? DBG_MASK_PORT_WRITE : DBG_MASK_NONE) |
                   (portF.at(i) == TXT_YES ? DBG_MASK_PORT_FREEZE : DBG_MASK_NONE);
        portAdd(static_cast<uint16_t>(hex2int(portAddr.at(i))), mask, false);
    }

    // add all the equate files and load them in
    m_equateFiles = info.value(QStringLiteral("equates/files")).toStringList();

    disasm.map.clear();
    disasm.reverse.clear();
    markDisasmGotoCompletionsDirty();
    for (QString &equFile : m_equateFiles) {
        equatesAddFile(equFile);
    }

    for (unsigned id = 0; id < kRegIdToName.size(); ++id) {
        const QString keyBase = QStringLiteral("regwatch/") + QString(kRegIdToName[id]);
        const QString rKey = keyBase + QStringLiteral("/read");
        const QString wKey = keyBase + QStringLiteral("/write");
        const QString rVal = info.value(rKey).toString();
        const QString wVal = info.value(wKey).toString();
        if (!rVal.isEmpty()) {
            debug_reg_watch(id, DBG_MASK_READ, rVal == TXT_YES || rVal.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0);
        }
        if (!wVal.isEmpty()) {
            debug_reg_watch(id, DBG_MASK_WRITE, wVal == TXT_YES || wVal.compare(QStringLiteral("true"), Qt::CaseInsensitive) == 0);
        }
    }
}

void MainWindow::debugExportFile(const QString &filename) const {
    if (filename.isEmpty()) {
        return;
    }
    int i;

    QSettings info(filename, QSettings::IniFormat);

    // Set the file format version
    info.setValue(QStringLiteral("version"), VERSION_DBG);

    // Save the breakpoint information
    QStringList breakLabel;
    QStringList breakAddr;
    QStringList breakSet;
    for(i = 0; i < m_breakpoints->rowCount(); i++) {
        if (m_breakpoints->item(i, BREAK_ADDR_COL)->text() != DEBUG_UNSET_ADDR) {
            breakLabel.append(m_breakpoints->item(i, BREAK_NAME_COL)->text());
            breakAddr.append(m_breakpoints->item(i, BREAK_ADDR_COL)->text());
            breakSet.append(static_cast<QAbstractButton *>(m_breakpoints->cellWidget(i, BREAK_ENABLE_COL))->isChecked() ? TXT_YES : TXT_NO);
        }
    }

    info.setValue(QStringLiteral("breakpoints/label"), breakLabel);
    info.setValue(QStringLiteral("breakpoints/address"), breakAddr);
    info.setValue(QStringLiteral("breakpoints/enable"), breakSet);

    // Save watchpoint information
    QStringList watchLabel;
    QStringList watchLow;
    QStringList watchHigh;
    QStringList watchR;
    QStringList watchW;
    QStringList watchC;
    for(i = 0; i < m_watchpoints->rowCount(); i++) {
        if (m_watchpoints->item(i, WATCH_LOW_COL)->text() != DEBUG_UNSET_ADDR) {
            watchLabel.append(m_watchpoints->item(i, WATCH_NAME_COL)->text());
            watchLow.append(m_watchpoints->item(i, WATCH_LOW_COL)->text());
            watchHigh.append(m_watchpoints->item(i, WATCH_HIGH_COL)->text());
            watchR.append(static_cast<QAbstractButton *>(m_watchpoints->cellWidget(i, WATCH_READ_COL))->isChecked() ? TXT_YES : TXT_NO);
            watchW.append(static_cast<QAbstractButton *>(m_watchpoints->cellWidget(i, WATCH_WRITE_COL))->isChecked() ? TXT_YES : TXT_NO);
            watchC.append(watchIsCount(i) ? TXT_YES : TXT_NO);
        }
    }

    info.setValue(QStringLiteral("watchpoints/label"), watchLabel);
    info.setValue(QStringLiteral("watchpoints/low"), watchLow);
    info.setValue(QStringLiteral("watchpoints/high"), watchHigh);
    info.setValue(QStringLiteral("watchpoints/read"), watchR);
    info.setValue(QStringLiteral("watchpoints/write"), watchW);
    info.setValue(QStringLiteral("watchpoints/count"), watchC);

    // Save port monitor information
    QStringList portAddr;
    QStringList portR;
    QStringList portW;
    QStringList portF;
    for(i = 0; i < m_ports->rowCount(); i++) {
        if (m_ports->item(i, PORT_ADDR_COL)->text() != DEBUG_UNSET_PORT) {
            portAddr.append(m_ports->item(i, PORT_ADDR_COL)->text());
            portR.append(static_cast<QAbstractButton *>(m_ports->cellWidget(i, PORT_READ_COL))->isChecked() ? TXT_YES : TXT_NO);
            portW.append(static_cast<QAbstractButton *>(m_ports->cellWidget(i, PORT_WRITE_COL))->isChecked() ? TXT_YES : TXT_NO);
            portF.append(static_cast<QAbstractButton *>(m_ports->cellWidget(i, PORT_FREEZE_COL))->isChecked() ? TXT_YES : TXT_NO);
        }
    }

    info.setValue(QStringLiteral("portmonitor/address"), portAddr);
    info.setValue(QStringLiteral("portmonitor/read"), portR);
    info.setValue(QStringLiteral("portmonitor/write"), portW);
    info.setValue(QStringLiteral("portmonitor/freeze"), portF);

    info.setValue(QStringLiteral("equates/files"), m_equateFiles);

    // Save register watch settings
    for (unsigned id = 0; id < kRegIdToName.size(); ++id) {
        const QString keyBase = QStringLiteral("regwatch/") + QString(kRegIdToName[id]);
        const int mask = debug_reg_get_mask(id);
        info.setValue(keyBase + QStringLiteral("/read"), (mask & DBG_MASK_READ) ? TXT_YES : TXT_NO);
        info.setValue(keyBase + QStringLiteral("/write"), (mask & DBG_MASK_WRITE) ? TXT_YES : TXT_NO);
    }
    info.sync();
}

QString MainWindow::debugGetFile(bool save) {
    QString file;
    QFileDialog dialog(this);

    dialog.setAcceptMode(save ? QFileDialog::AcceptSave : QFileDialog::AcceptOpen);
    dialog.setFileMode(QFileDialog::AnyFile);
    dialog.setDirectory(m_dir);
    dialog.setNameFilter(tr("Debugging Info (*.ini)"));
    dialog.setWindowTitle(save ? tr("Debugger Export") : tr("Debugger Import"));
    dialog.setDefaultSuffix(QStringLiteral("ini"));
    dialog.exec();

    if (!dialog.selectedFiles().isEmpty()) {
        QStringList selected = dialog.selectedFiles();
        file = selected.first();
    }

    m_dir = dialog.directory();
    return file;
}

void MainWindow::debugRaise() {
    debug_clear_basic_step();
    debugEnable();
    debugPopulate();
    connect(m_shortcutStepIn, &QShortcut::activated, this, &MainWindow::stepIn);
    connect(m_shortcutStepOver, &QShortcut::activated, this, &MainWindow::stepOver);
    connect(m_shortcutStepNext, &QShortcut::activated, this, &MainWindow::stepNext);
    connect(m_shortcutStepOut, &QShortcut::activated, this, &MainWindow::stepOut);
    ui->lcd->disableBlend();
}

void MainWindow::debugExecute(uint32_t offset, uint8_t cmd) {
    m_useSoftCom = true;

    if (offset == 0xFF) {
        int tmp;
        switch (cmd) {
            case CMD_ABORT:
                ui->debuggerLabel->setText(QStringLiteral("Program Aborted"));
                debugRaise();
                m_useSoftCom = false;
                return; // don't exit the debugger
            case CMD_DEBUG:
                ui->debuggerLabel->setText(QStringLiteral("Program Entered Debugger"));
                debugRaise();
                m_useSoftCom = false;
                return; // don't exit the debugger
            case CMD_SET_BREAKPOINT:
                breakAdd(breakNextLabel(), cpu.registers.DE, true, false, false);
                break;
            case CMD_REM_BREAKPOINT:
                breakRemove(cpu.registers.DE);
                break;
            case CMD_SET_R_WATCHPOINT:
                watchRemove(cpu.registers.DE);
                if (cpu.registers.bc.l > 0) {
                    watchAdd(watchNextLabel(), cpu.registers.DE, cpu.registers.DE + cpu.registers.bc.l - 1, DBG_MASK_READ, false, false);
                }
                break;
            case CMD_SET_W_WATCHPOINT:
                watchRemove(cpu.registers.DE);
                if (cpu.registers.bc.l > 0) {
                    watchAdd(watchNextLabel(), cpu.registers.DE, cpu.registers.DE + cpu.registers.bc.l - 1, DBG_MASK_WRITE, false, false);
                }
                break;
            case CMD_SET_RW_WATCHPOINT:
                watchRemove(cpu.registers.DE);
                if (cpu.registers.bc.l > 0) {
                    watchAdd(watchNextLabel(), cpu.registers.DE, cpu.registers.DE + cpu.registers.bc.l - 1, DBG_MASK_RW, false, false);
                }
                break;
            case CMD_REM_WATCHPOINT:
                watchRemove(cpu.registers.DE);
                break;
            case CMD_REM_ALL_BREAK:
                tmp = m_breakpoints->rowCount();
                for (int i = 0; i < tmp; i++) {
                    breakRemoveRow(0);
                }
                break;
            case CMD_REM_ALL_WATCH:
                tmp = m_watchpoints->rowCount();
                for (int i = 0; i < tmp; i++) {
                    watchRemoveRow(0);
                }
                break;
            case CMD_SET_E_WATCHPOINT:
                watchRemove(cpu.registers.DE);
                if (cpu.registers.bc.l > 0) {
                    watchAdd(watchNextLabel(), cpu.registers.DE, cpu.registers.bc.l, DBG_MASK_NONE, false, false);
                }
                break;
            default:
                console(QStringLiteral("[CEmu] Unknown debug Command: 0x") +
                        QString::number(cmd, 16).rightJustified(2, '0') +
                        QStringLiteral(",0x") +
                        QString::number(offset + 0xFFFF00, 16) +
                        QStringLiteral("\n"), EmuThread::ConsoleErr);
                break;
        }
    }

    m_useSoftCom = false;

    // continue emulation
    if (guiDebug) {
        debugRaise();
    } else {
        emu.debug(false, EmuThread::RequestDebugger);
    }
}

void MainWindow::debugCommand(int reason, uint32_t data) {
    if (!guiEmuValid) {
        emu.resume();
        return;
    }

    // handle live basic commands first
    if (reason > DBG_BASIC_LIVE_START && reason < DBG_BASIC_LIVE_END) {
        guiDebug = true;
        const QStringList watchedChanges = reason == DBG_BASIC_CURPC_WRITE &&
                                                   m_varTableModel->hasWatchedVariables()
            ? m_varTableModel->checkWatchedVariables()
            : QStringList();
        if (!watchedChanges.isEmpty()) {
            if (!emitLuaEvent("basic-variable-change", [&watchedChanges](sol::table &payload) {
                    sol::state_view view(payload.lua_state());
                    sol::table variables = view.create_table(static_cast<int>(watchedChanges.size()), 0);
                    for (int index = 0; index < watchedChanges.size(); ++index) {
                        variables[index + 1] = watchedChanges[index].toStdString();
                    }
                    payload["variables"] = variables;
                    payload["program"] = debugBasicGetPrgmName().toStdString();
                    payload["pc"] = cpu.registers.PC;
                })) {
                guiDebug = false;
                emu.resume();
                return;
            }
            debugBasicUpdate(true);
            ui->debuggerLabel->setText(
                tr("BASIC variable changed: %1").arg(watchedChanges.join(QStringLiteral(", "))));
            debugBasicRaise();
            return;
        }
        if (reason == DBG_BASIC_BASIC_PROG_WRITE) {
            debugBasicPrgmLookup(false, Q_NULLPTR);
        } else if (reason == DBG_BASIC_CURPC_WRITE) {
            debugBasicUpdate(false);
        }
        guiDebug = false;
        emu.resume();
        return;
    }

    if (reason == DBG_READY) {
        guiReset = false;
        navDisasmClear();
        emu.resume();
        return;
    }

    if (guiReset) {
        emu.resume();
        return;
    }

    uint32_t addr;

    // This means the program is trying to send us a debug command. Let's see what we can do with that information
    if (reason >= DBG_NUMBER) {
        debugExecute(static_cast<uint32_t>(reason - DBG_PORT_RANGE), static_cast<uint8_t>(data));
        return;
    }

    QString input, type, text;
    QString label = QStringLiteral("Unknown");
    bool valid = false;

    switch (reason) {
        case DBG_BREAKPOINT:
            input = int2hex(data, 6);

            for (int i = 0; i < m_breakpoints->rowCount(); i++) {
                if (m_breakpoints->item(i, BREAK_ADDR_COL)->text() == input) {
                    label = m_breakpoints->item(i, BREAK_NAME_COL)->text();
                    valid = true;
                    break;
                }
            }
            if (valid == false) {
                emu.resume();
                return;
            }

            if (!emitLuaEvent("breakpoint", [data, &label](sol::table &payload) {
                    payload["address"] = data;
                    payload["label"] = label.toStdString();
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }

            text = tr("Hit breakpoint ") + input + QStringLiteral(" (") + label + QStringLiteral(")");
            break;
        case DBG_WATCHPOINT_READ:
        case DBG_WATCHPOINT_WRITE:
            input = int2hex(data, 6);
            addr = static_cast<uint32_t>(hex2int(input));
            type = (reason == DBG_WATCHPOINT_READ) ? tr("read") : tr("write");
            text = tr("Hit ") + type + tr(" watchpoint ") + input;

            for (int i = 0; i < m_watchpoints->rowCount(); i++) {
                uint32_t low = static_cast<uint32_t>(hex2int(m_watchpoints->item(i, WATCH_LOW_COL)->text()));
                uint32_t high = static_cast<uint32_t>(hex2int(m_watchpoints->item(i, WATCH_HIGH_COL)->text()));
                if (addr >= low && addr <= high) {
                    label = m_watchpoints->item(i, WATCH_NAME_COL)->text();
                    valid = true;
                    break;
                }
            }
            if (valid == false) {
                emu.resume();
                return;
            }

            if (!emitLuaEvent("watchpoint", [reason, addr, &label](sol::table &payload) {
                    payload["address"] = addr;
                    payload["label"] = label.toStdString();
                    payload["write"] = reason == DBG_WATCHPOINT_WRITE;
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }

            text = tr("Hit ") + type + tr(" watchpoint ") + input + QStringLiteral(" (") + label + QStringLiteral(")");
            break;
        case DBG_REG_READ:
        case DBG_REG_WRITE: {
            const QString rn = kRegIdToName[data];
            if (!emitLuaEvent(reason == DBG_REG_READ ? "register-read" : "register-write",
                              [reason, data, &rn](sol::table &payload) {
                    payload["id"] = data;
                    payload["name"] = rn.toStdString();
                    payload["write"] = reason == DBG_REG_WRITE;
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }
            text = reason == DBG_REG_READ ? tr("Read register %1").arg(rn)
                                          : tr("Wrote register %1").arg(rn);
            break;
        }
        case DBG_PORT_READ:
        case DBG_PORT_WRITE:
            input = int2hex(data, 4);
            type = (reason == DBG_PORT_READ) ? tr("Read") : tr("Wrote");
            if (!emitLuaEvent(reason == DBG_PORT_READ ? "peripheral-read" : "peripheral-write",
                              [reason, data](sol::table &payload) {
                    payload["address"] = data;
                    payload["range"] = static_cast<unsigned int>(data >> 12);
                    payload["value"] = port_peek_byte(static_cast<uint16_t>(data));
                    payload["write"] = reason == DBG_PORT_WRITE;
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }
            text = type + tr(" port ") + input;
            break;
        case DBG_NMI_TRIGGERED:
            text = tr("NMI triggered");
            break;
        case DBG_WATCHDOG_TIMEOUT:
            text = tr("Watchdog timeout");
            break;
        case DBG_MISC_RESET:
            text = tr("Misc. reset");
            break;
        case DBG_BASIC_RECONFIG:
            guiDebug = true;
            debugBasicReconfigure(false);
            guiDebug = false;
            emu.resume();
            return;
        case DBG_BASIC_BREAKPOINT: {
            int index = 0;
            if (debugBasicPrgmLookup(true, &index) == DBG_BASIC_NO_EXECUTING_PRGM ||
                index >= m_basicPrgmsTokensMap.size() || data >= static_cast<uint32_t>(m_basicPrgmsTokensMap[index].size())) {
                emu.resume();
                return;
            }
            debugBasicUpdate(true);
            const int line = m_basicPrgmsTokensMap[index][data].line + 1;
            const QString program = debugBasicGetPrgmName();
            if (!emitLuaEvent("basic-breakpoint", [data, line, &program](sol::table &payload) {
                    payload["program"] = program.toStdString();
                    payload["line"] = line;
                    payload["byteOffset"] = data;
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }
            text = tr("Hit BASIC source breakpoint in %1 at line %2").arg(program).arg(line);
            break;
        }
        case DBG_BASIC_STEP: {
            if (debugBasicUpdate(false) == DBG_BASIC_NO_EXECUTING_PRGM) {
                emu.resume();
                return;
            }
            const uint32_t begin = mem_peek_long(DBG_BASIC_BEGPC);
            const uint32_t current = mem_peek_long(DBG_BASIC_CURPC);
            int line = 0;
            const int index = m_basicCodeIndex;
            if (current >= begin && index >= 0 && index < m_basicPrgmsTokensMap.size()) {
                const uint32_t offset = current - begin;
                if (offset < static_cast<uint32_t>(m_basicPrgmsTokensMap[index].size())) {
                    line = m_basicPrgmsTokensMap[index][offset].sourceLine + 1;
                }
            }
            if (!emitLuaEvent("basic-step", [current, begin, line](sol::table &payload) {
                    payload["program"] = debugBasicGetPrgmName().toStdString();
                    payload["line"] = line;
                    payload["byteOffset"] = current - begin;
                    payload["pc"] = cpu.registers.PC;
                })) {
                emu.resume();
                return;
            }
            break;
        }
        case DBG_USER:
        default:
            debugRaise();
            return;
    }

    // Only forward accepted triggers, after checking rows and Lua conditions.
    if (debug_forward_to_gdb()) {
        emu.resume();
        return;
    }
    if (!text.isEmpty()) {
        ui->debuggerLabel->setText(text);
    }
    if (reason == DBG_BASIC_BREAKPOINT || reason == DBG_BASIC_STEP) {
        debugBasicRaise();
        return;
    }
    debugRaise();
    if (reason == DBG_WATCHPOINT_READ || reason == DBG_WATCHPOINT_WRITE) {
        // Raise the debugger first so the memory docks are updated.
        gotoMemAddrNoRaise(data);
    }
}

void MainWindow::debugSync() const {
    if (!guiDebug) {
        return;
    }

    // Update all the changes in the core
    cpu.registers.AF = static_cast<uint16_t>(hex2int(ui->afregView->text()));
    cpu.registers.HL = static_cast<uint32_t>(hex2int(ui->hlregView->text()));
    cpu.registers.DE = static_cast<uint32_t>(hex2int(ui->deregView->text()));
    cpu.registers.BC = static_cast<uint32_t>(hex2int(ui->bcregView->text()));
    cpu.registers.IX = static_cast<uint32_t>(hex2int(ui->ixregView->text()));
    cpu.registers.IY = static_cast<uint32_t>(hex2int(ui->iyregView->text()));

    cpu.registers._AF = static_cast<uint16_t>(hex2int(ui->af_regView->text()));
    cpu.registers._HL = static_cast<uint32_t>(hex2int(ui->hl_regView->text()));
    cpu.registers._DE = static_cast<uint32_t>(hex2int(ui->de_regView->text()));
    cpu.registers._BC = static_cast<uint32_t>(hex2int(ui->bc_regView->text()));

    cpu.registers.SPL = static_cast<uint32_t>(hex2int(ui->splregView->text()));
    cpu.registers.SPS = static_cast<uint16_t>(hex2int(ui->spsregView->text()));

    cpu.registers.MBASE = static_cast<uint8_t>(hex2int(ui->mbregView->text()));
    cpu.registers.I = static_cast<uint16_t>(hex2int(ui->iregView->text()));
    uint8_t r = hex2int(ui->rregView->text());
    cpu.registers.R = uint8_t(r << 1 | r >> 7);
    cpu.IM = static_cast<uint8_t>(hex2int(ui->imregView->text()));
    cpu.IM += !!cpu.IM;

    cpu.registers.flags.Z = ui->checkZ->isChecked();
    cpu.registers.flags.C = ui->checkC->isChecked();
    cpu.registers.flags.H = ui->checkHC->isChecked();
    cpu.registers.flags.PV = ui->checkPV->isChecked();
    cpu.registers.flags.N = ui->checkN->isChecked();
    cpu.registers.flags.S = ui->checkS->isChecked();
    cpu.registers.flags._5 = ui->check5->isChecked();
    cpu.registers.flags._3 = ui->check3->isChecked();

    cpu.halted = ui->checkHalted->isChecked();
    cpu.ADL = ui->checkADL->isChecked();
    cpu.MADL = ui->checkMADL->isChecked();
    cpu.halted = ui->checkHalted->isChecked();
    cpu.IEF1 = ui->checkIEF1->isChecked();
    cpu.IEF2 = ui->checkIEF2->isChecked();

    debug.totalCycles = ui->cycleView->text().toLongLong() + (m_ignoreDmaCycles ? debug.dmaCycles : 0);
    debug.flashCacheMisses = ui->flashMissesView->text().toUInt();

    uint32_t uiPC = static_cast<uint32_t>(hex2int(ui->pcregView->text()));
    if (cpu.registers.PC != uiPC) {
        cpu_flush(uiPC, ui->checkADL->isChecked());
    }

    backlight.brightness = static_cast<uint8_t>(ui->brightnessSlider->value());
    backlight.factor = (310u - backlight.brightness) / 160.0f;
    panel.gammaDirty = true;

    lcd.upbase = static_cast<uint32_t>(hex2int(ui->lcdbaseView->text()));
    lcd.upcurr = static_cast<uint32_t>(hex2int(ui->lcdcurrView->text()));

    lcd.control &= ~14u;
    lcd.control |= static_cast<unsigned int>(ui->bppView->currentIndex() << 1);

    set_reset(ui->checkPowered->isChecked(), 0x800u, lcd.control);
    set_reset(ui->checkBEPO->isChecked(), 0x400u, lcd.control);
    set_reset(ui->checkBEBO->isChecked(), 0x200u, lcd.control);
    set_reset(ui->checkBGR->isChecked(), 0x100u, lcd.control);
    uint32_t panelClockRate = static_cast<uint32_t>(ui->lcdFreqView->text().toDouble() * 1e6);
    if (panelClockRate < 9500000) {
        panelClockRate = 9500000;
    }
    if (panelClockRate > 10500000) {
        panelClockRate = 10500000;
    }
    if (panelClockRate != panel.clockRate) {
        panel.clockRate = panelClockRate;
        panel_update_clock_rate();
    }

    set_cpu_clock(static_cast<uint32_t>(ui->freqView->text().toDouble() * 1e6));

    lcd_update();

    m_lcdDebug->sync();

    ui->debuggerLabel->clear();

    if (guiDebugBasic && !m_basicShowLiveExecution) {
        debugBasicClearHighlights();
    }
}

void MainWindow::debugGuiState(bool state) const {
    if (state) {
        ui->buttonRun->setText(tr("Run"));
        ui->buttonRun->setIcon(m_iconRun);
    } else {
        ui->buttonRun->setText(tr("Stop"));
        ui->buttonRun->setIcon(m_iconStop);
        ui->debuggerLabel->clear();
    }

    m_disasm->setEnabled(state);
    m_lcdDebug->setEditingEnabled(state);
    ui->buttonGoto->setEnabled(state);
    ui->buttonStepIn->setEnabled(state);
    ui->buttonStepOver->setEnabled(state);
    ui->buttonStepNext->setEnabled(state);
    ui->buttonStepOut->setEnabled(state);
    ui->buttonUntilRet->setEnabled(state);
    ui->buttonCertID->setEnabled(state);
    ui->groupCPU->setEnabled(state);
    ui->groupFlags->setEnabled(state);
    ui->groupRegisters->setEnabled(state);
    ui->groupInterrupts->setEnabled(state);
    ui->groupStack->setEnabled(state);
    updateMemoryGuiState(state);
    ui->cycleView->setEnabled(state);
    ui->flashAvgView->setEnabled(state);
    ui->flashMissesView->setEnabled(state);
    ui->freqView->setEnabled(state);
    ui->groupRTC->setEnabled(state);
    ui->groupGPT->setEnabled(state);
    ui->groupLcdState->setEnabled(state);
    ui->groupLcdRegs->setEnabled(state);
    ui->groupBattery->setEnabled(state);
    ui->groupTrigger->setEnabled(state);

    ui->opView->setEnabled(state && m_normalOs);
    ui->vatView->setEnabled(state && m_normalOs);
    ui->opStack->setEnabled(state && m_normalOs);
    ui->fpStack->setEnabled(state && m_normalOs);

    ui->buttonSend->setEnabled(!state);
    ui->buttonResendFiles->setEnabled(!state);
    ui->buttonClipboardListToL1->setEnabled(!state);

    debugBasicGuiState(state);
}

void MainWindow::debugToggle() {
    bool state = guiDebug;

    if (m_pathRom.isEmpty()) {
        return;
    }

    if (state) {
        debugSync();
        debugDisable();
    }

    emu.debug(!state, EmuThread::RequestDebugger);
}

void MainWindow::debugPopulate() {
    QString tmp;

    tmp = int2hex(cpu.registers.AF, 4);
    ui->afregView->setPalette(tmp == ui->afregView->text() ? m_cNone : m_cBack);
    ui->afregView->setText(tmp);

    tmp = int2hex(cpu.registers.HL, 6);
    ui->hlregView->setPalette(tmp == ui->hlregView->text() ? m_cNone : m_cBack);
    ui->hlregView->setText(tmp);

    tmp = int2hex(cpu.registers.DE, 6);
    ui->deregView->setPalette(tmp == ui->deregView->text() ? m_cNone : m_cBack);
    ui->deregView->setText(tmp);

    tmp = int2hex(cpu.registers.BC, 6);
    ui->bcregView->setPalette(tmp == ui->bcregView->text() ? m_cNone : m_cBack);
    ui->bcregView->setText(tmp);

    tmp = int2hex(cpu.registers.IX, 6);
    ui->ixregView->setPalette(tmp == ui->ixregView->text() ? m_cNone : m_cBack);
    ui->ixregView->setText(tmp);

    tmp = int2hex(cpu.registers.IY, 6);
    ui->iyregView->setPalette(tmp == ui->iyregView->text() ? m_cNone : m_cBack);
    ui->iyregView->setText(tmp);

    tmp = int2hex(cpu.registers._AF, 4);
    ui->af_regView->setPalette(tmp == ui->af_regView->text() ? m_cNone : m_cBack);
    ui->af_regView->setText(tmp);

    tmp = int2hex(cpu.registers._HL, 6);
    ui->hl_regView->setPalette(tmp == ui->hl_regView->text() ? m_cNone : m_cBack);
    ui->hl_regView->setText(tmp);

    tmp = int2hex(cpu.registers._DE, 6);
    ui->de_regView->setPalette(tmp == ui->de_regView->text() ? m_cNone : m_cBack);
    ui->de_regView->setText(tmp);

    tmp = int2hex(cpu.registers._BC, 6);
    ui->bc_regView->setPalette(tmp == ui->bc_regView->text() ? m_cNone : m_cBack);
    ui->bc_regView->setText(tmp);

    tmp = int2hex(cpu.registers.SPS, 4);
    ui->spsregView->setPalette(tmp == ui->spsregView->text() ? m_cNone : m_cBack);
    ui->spsregView->setText(tmp);

    tmp = int2hex(cpu.registers.SPL, 6);
    ui->splregView->setPalette(tmp == ui->splregView->text() ? m_cNone : m_cBack);
    ui->splregView->setText(tmp);

    tmp = int2hex(cpu.registers.MBASE, 2);
    ui->mbregView->setPalette(tmp == ui->mbregView->text() ? m_cNone : m_cBack);
    ui->mbregView->setText(tmp);

    tmp = int2hex(cpu.registers.I, 4);
    ui->iregView->setPalette(tmp == ui->iregView->text() ? m_cNone : m_cBack);
    ui->iregView->setText(tmp);

    tmp = int2hex(cpu.IM - !!cpu.IM, 1);
    ui->imregView->setPalette(tmp == ui->imregView->text() ? m_cNone : m_cBack);
    ui->imregView->setText(tmp);

    tmp = int2hex(cpu.registers.PC, 6);
    ui->pcregView->setPalette(tmp == ui->pcregView->text() ? m_cNone : m_cBack);
    ui->pcregView->setText(tmp);

    tmp = int2hex(uint8_t(cpu.registers.R >> 1 | cpu.registers.R << 7), 2);
    ui->rregView->setPalette(tmp == ui->rregView->text() ? m_cNone : m_cBack);
    ui->rregView->setText(tmp);

    tmp = int2hex(lcd.upbase, 6);
    ui->lcdbaseView->setPalette(tmp == ui->lcdbaseView->text() ? m_cNone : m_cBack);
    ui->lcdbaseView->setText(tmp);

    tmp = int2hex(lcd.upcurr, 6);
    ui->lcdcurrView->setPalette(tmp == ui->lcdcurrView->text() ? m_cNone : m_cBack);
    ui->lcdcurrView->setText(tmp);

    tmp = QString::number(panel.clockRate / 1e6);
    ui->lcdFreqView->setPalette(tmp == ui->lcdFreqView->text() ? m_cNone : m_cBack);
    ui->lcdFreqView->setText(tmp);

    tmp = QString::number(sched_get_clock_rate(CLOCK_CPU) / 1e6);
    ui->freqView->setPalette(tmp == ui->freqView->text() ? m_cNone : m_cBack);
    ui->freqView->setText(tmp);

    tmp = QString::number(debug.totalCycles - (m_ignoreDmaCycles ? debug.dmaCycles : 0));
    ui->cycleView->setPalette(tmp == ui->cycleView->text() ? m_cNone : m_cBack);
    ui->cycleView->setText(tmp);

    tmp = QString::number((double)debug.flashDelayCycles / debug.flashTotalAccesses + debug.flashWaitStates);
    ui->flashAvgView->setPalette(tmp == ui->flashAvgView->text() ? m_cNone : m_cBack);
    ui->flashAvgView->setText(tmp);

    tmp = QString::number(debug.flashCacheMisses);
    ui->flashMissesView->setPalette(tmp == ui->flashMissesView->text() ? m_cNone : m_cBack);
    ui->flashMissesView->setText(tmp);

    tmp = QString::number(rtc.counter.sec);
    ui->seconds->setPalette(tmp == ui->seconds->text() ? m_cNone : m_cBack);
    ui->seconds->setText(tmp);

    tmp = QString::number(rtc.counter.min);
    ui->minutes->setPalette(tmp == ui->minutes->text() ? m_cNone : m_cBack);
    ui->minutes->setText(tmp);

    tmp = QString::number(rtc.counter.hour);
    ui->hours->setPalette(tmp == ui->hours->text() ? m_cNone : m_cBack);
    ui->hours->setText(tmp);

    tmp = QString::number(rtc.counter.day);
    ui->days->setPalette(tmp == ui->days->text() ? m_cNone : m_cBack);
    ui->days->setText(tmp);

    tmp = QString::number(gpt.timer[0].counter);
    ui->timer1->setPalette(tmp == ui->timer1->text() ? m_cNone : m_cBack);
    ui->timer1->setText(tmp);

    tmp = QString::number(gpt.timer[0].reset);
    ui->timer1r->setPalette(tmp == ui->timer1r->text() ? m_cNone : m_cBack);
    ui->timer1r->setText(tmp);

    tmp = QString::number(gpt.timer[1].counter);
    ui->timer2->setPalette(tmp == ui->timer2->text() ? m_cNone : m_cBack);
    ui->timer2->setText(tmp);

    tmp = QString::number(gpt.timer[1].reset);
    ui->timer2r->setPalette(tmp == ui->timer2r->text() ? m_cNone : m_cBack);
    ui->timer2r->setText(tmp);

    tmp = QString::number(gpt.timer[2].counter);
    ui->timer3->setPalette(tmp == ui->timer3->text() ? m_cNone : m_cBack);
    ui->timer3->setText(tmp);

    tmp = QString::number(gpt.timer[2].reset);
    ui->timer3r->setPalette(tmp == ui->timer3r->text() ? m_cNone : m_cBack);
    ui->timer3r->setText(tmp);

    batterySetCharging(control.batteryCharging);
    batterySet(control.setBatteryStatus);

    ui->bppView->setCurrentIndex((lcd.control >> 1) & 7);

    ui->check3->setChecked(cpu.registers.flags._3);
    ui->check5->setChecked(cpu.registers.flags._5);
    ui->checkZ->setChecked(cpu.registers.flags.Z);
    ui->checkC->setChecked(cpu.registers.flags.C);
    ui->checkHC->setChecked(cpu.registers.flags.H);
    ui->checkPV->setChecked(cpu.registers.flags.PV);
    ui->checkN->setChecked(cpu.registers.flags.N);
    ui->checkS->setChecked(cpu.registers.flags.S);

    ui->checkADL->blockSignals(true);
    ui->checkADL->setChecked(cpu.ADL);
    ui->checkADL->blockSignals(false);
    ui->checkMADL->setChecked(cpu.MADL);
    ui->checkHalted->setChecked(cpu.halted);
    ui->checkIEF1->setChecked(cpu.IEF1);
    ui->checkIEF2->setChecked(cpu.IEF2);

    ui->checkPowered->setChecked(lcd.control & 0x800);
    ui->checkBEPO->setChecked(lcd.control & 0x400);
    ui->checkBEBO->setChecked(lcd.control & 0x200);
    ui->checkBGR->setChecked(lcd.control & 0x100);
    ui->brightnessSlider->setValue(backlight.brightness);

    m_lcdDebug->populate();

    m_ports->blockSignals(true);
    m_watchpoints->blockSignals(true);

    for (int i = 0; i < m_ports->rowCount(); i++) {
        portPopulate(i);
    }

    m_ports->blockSignals(false);
    m_watchpoints->blockSignals(false);

    osUpdate();
    stackUpdate();
    disasmUpdateAddr(m_prevDisasmAddr = cpu.registers.PC, true);
    // Track step navigation: append on control-flow (branch taken),
    // replace on linear advance. Non-step stops do not modify history
    if (m_stepCtx.active) {
        bool tookBranch = (static_cast<uint32_t>(cpu.registers.PC) != m_stepCtx.seqNext);
        if (tookBranch) {
            navDisasmPush(m_prevDisasmAddr, true);
        } else {
            navDisasmReplace(m_prevDisasmAddr, true);
        }
        m_stepCtx.active = false;
    }

    memUpdate();

    if (guiDebugBasic) {
        debugBasicUpdate(true);
    }

    if (guiReceive) {
        varShow();
    }
}

// ------------------------------------------------
// Clock items
// ------------------------------------------------

void MainWindow::debugZeroCycles() const {
    debug.totalCycles = 0;
    debug.dmaCycles = 0;
    debug.flashCacheMisses = 0;
    debug.flashTotalAccesses = 0;
    debug.flashDelayCycles = 0;
    ui->cycleView->setText(QStringLiteral("0"));
    ui->cycleView->repaint();
    ui->flashMissesView->setText(QStringLiteral("0"));
    ui->flashMissesView->repaint();
    ui->flashAvgView->setText(QStringLiteral("nan"));
    ui->flashAvgView->repaint();
}

// ------------------------------------------------
// Breakpoints
// ------------------------------------------------

void MainWindow::breakSetPrev(QTableWidgetItem *current, [[maybe_unused]] QTableWidgetItem *previous) {
    if (current == Q_NULLPTR || current->text().isEmpty()) {
        return;
    }

    if (current->column() == BREAK_ADDR_COL) {
        m_prevBreakAddr = current->text();
    }
}

void MainWindow::breakRemoveRow(int row) {
    uint32_t address = static_cast<uint32_t>(hex2int(m_breakpoints->item(row, BREAK_ADDR_COL)->text()));

    debug_watch(address, DBG_MASK_EXEC, false);
    if (!m_guiAdd && !m_useSoftCom) {
        disasmUpdate();
        memUpdate();
    }
    m_breakpoints->removeRow(row);
}

void MainWindow::breakRemoveSelected() {
    for (int row = 0; row < m_breakpoints->rowCount(); row++){
        if (sender() == m_breakpoints->cellWidget(row, BREAK_REMOVE_COL)) {
            breakRemoveRow(row);
            break;
        }
    }
}

void MainWindow::breakRemove(uint32_t address) {
    for (int row = 0; row < m_breakpoints->rowCount(); row++) {
        uint32_t test = static_cast<uint32_t>(hex2int(m_breakpoints->item(row, BREAK_ADDR_COL)->text()));
        if (address == test) {
            breakRemoveRow(row);
            break;
        }
    }
}

void MainWindow::contextBreakpoint(const QPoint &posa) {
    QTableWidgetItem *item = m_breakpoints->itemAt(posa);
    if (item == Q_NULLPTR || item->column() != BREAK_ADDR_COL || item->text() == DEBUG_UNSET_ADDR) {
        return;
    }

    bool ok = false;
    uint32_t address = item->text().toUInt(&ok, 16);
    if (!ok) {
        return;
    }

    QMenu menu;
    QAction *gotoDisasm = gotoDisasmAction(&menu);
    QAction *gotoMem = gotoMemAction(&menu);

    QAction *selected = menu.exec(m_breakpoints->viewport()->mapToGlobal(posa));
    if (selected == gotoDisasm) {
        debugForce();
        gotoDisasmAddr(address);
    } else if (selected == gotoMem) {
        debugForce();
        gotoMemAddr(address);
    }
}

int MainWindow::breakGetMask(int row) const {
    int mask;
    if (static_cast<QAbstractButton *>(m_breakpoints->cellWidget(row, BREAK_ENABLE_COL))->isChecked()) {
        mask = DBG_MASK_EXEC;
    } else {
        mask = DBG_MASK_NONE;
    }
    return mask;
}

static bool isDefaultDebugLabel(const QString &label) {
    bool ok = false;
    if (!label.startsWith(QStringLiteral("Label"))) {
        return false;
    }
    label.mid(5).toInt(&ok);
    return ok;
}

static QString symbolLabelForAddress(uint32_t address, const QString &fallback) {
    QString label;
    const auto range = disasm.map.equal_range(address);
    for (auto it = range.first; it != range.second; ++it) {
        const QString candidate = QString::fromStdString(it->second);
        if (label.isEmpty() || candidate.compare(label, Qt::CaseInsensitive) < 0) {
            label = candidate;
        }
    }
    return label.isEmpty() ? fallback : label;
}

void MainWindow::breakModified(QTableWidgetItem *item) {
    if (item == Q_NULLPTR) {
        return;
    }

    int row = item->row();
    int col = item->column();
    QString addrStr;
    uint32_t addr;

    if (col == BREAK_NAME_COL) {
        updateLabels();
    } else if (col == BREAK_ADDR_COL){
        std::string s = item->text().toUpper().toStdString();
        QString equate;
        int mask;

        equate = getAddressOfEquate(s);
        if (!equate.isEmpty()) {
            s = equate.toStdString();
            m_breakpoints->blockSignals(true);
            if (m_breakpoints->item(row, BREAK_NAME_COL)->text() == (QStringLiteral("Label") + QString::number(row))) {
                m_breakpoints->item(row, BREAK_NAME_COL)->setText(item->text());
            }
            m_breakpoints->blockSignals(false);
        }

        if (isNotValidHex(s) || s.length() > 6) {
            item->setText(m_prevBreakAddr);
            return;
        }

        addr = static_cast<uint32_t>(hex2int(QString::fromStdString(s)));
        addrStr = int2hex(addr, 6);

        m_breakpoints->blockSignals(true);

        // Return if address is already set
        for (int i = 0; i < m_breakpoints->rowCount(); i++) {
            if (m_breakpoints->item(i, BREAK_ADDR_COL)->text() == addrStr && i != row) {
                item->setText(m_prevBreakAddr);
                m_breakpoints->blockSignals(false);
                return;
            }
        }

        mask = breakGetMask(row);

        if (m_prevBreakAddr != DEBUG_UNSET_ADDR) {
            debug_watch(hex2int(m_prevBreakAddr), DBG_MASK_EXEC, false);
        }
        item->setText(addrStr);
        if (isDefaultDebugLabel(m_breakpoints->item(row, BREAK_NAME_COL)->text())) {
            m_breakpoints->item(row, BREAK_NAME_COL)->setText(symbolLabelForAddress(addr, m_breakpoints->item(row, BREAK_NAME_COL)->text()));
        }
        debug_watch(addr, mask, true);
        m_breakpoints->blockSignals(false);
    }
    disasmUpdate();
    memUpdate();
}

QString MainWindow::breakNextLabel() const {
    return QStringLiteral("Label") + QString::number(m_breakpoints->rowCount());
}

QString MainWindow::watchNextLabel() const {
    return QStringLiteral("Label") + QString::number(m_watchpoints->rowCount());
}

void MainWindow::breakAddSlot() {
    breakAdd(breakNextLabel(), 0, true, false, true);
}

void MainWindow::breakAddGui() {
    uint32_t address = static_cast<uint32_t>(hex2int(m_disasm->getSelectedAddr()));

    QTextCursor c = m_disasm->textCursor();
    c.setCharFormat(m_disasm->currentCharFormat());

    m_guiAdd = true;

    breakAdd(breakNextLabel(), address, true, true, false);

    m_guiAdd = false;

    int32_t base = disasm.base;
    int32_t next = disasm.next;

    disasm.base = address;
    disasm.highlight.breakP = false;
    disasmGet();
    disasm.base = base;
    disasm.next = next;

    c.movePosition(QTextCursor::StartOfLine, QTextCursor::MoveAnchor);
    c.setPosition(c.position()+9, QTextCursor::MoveAnchor);
    c.deleteChar();

    // mark breakpoint
    if (disasm.highlight.breakP) {
        c.insertHtml(QStringLiteral("<b><font color='#800000'>X</font></b>"));
    } else {
        c.insertText(QStringLiteral(" "));
    }

    if (m_disasm->labelCheck()) {
        disasmUpdate();
        memUpdate();
    }
}

bool MainWindow::breakAdd(const QString &label, uint32_t addr, bool enabled, bool toggle, bool unset) {
    const int row = m_breakpoints->rowCount();
    QString addrStr;
    QString displayLabel = label;

    if (unset) {
        addrStr = DEBUG_UNSET_ADDR;
    } else {
        addrStr = int2hex((addr &= 0xFFFFFF), 6).toUpper();
        if (isDefaultDebugLabel(displayLabel)) {
            displayLabel = symbolLabelForAddress(addr, displayLabel);
        }
    }

    // return if address is already set
    for (int i = 0; i < row; i++) {
        if (m_breakpoints->item(i, BREAK_ADDR_COL)->text() == addrStr) {
            if (addrStr != DEBUG_UNSET_ADDR) {
                if (!m_useSoftCom) {
                    m_breakpoints->selectRow(i);
                    if (toggle) {
                        breakRemoveRow(i);
                    }
                } else {
                    ui->lcd->setFocus();
                }
                return false;
            }
        }
    }

    m_breakpoints->blockSignals(true);
    m_breakpoints->setRowCount(row + 1);

    QToolButton *btnRemove = new QToolButton;
    btnRemove->setIcon(m_iconRemove);

    QToolButton *btnEnable = new QToolButton;
    btnEnable->setIcon(enabled ? m_iconCheck : m_iconCheckGray);
    btnEnable->setCheckable(true);
    btnEnable->setChecked(enabled);

    QTableWidgetItem *itemLabel = new QTableWidgetItem(displayLabel);
    QTableWidgetItem *itemAddr = new QTableWidgetItem(addrStr);
    QTableWidgetItem *itemBreak = new QTableWidgetItem;
    QTableWidgetItem *itemRemove = new QTableWidgetItem;

    connect(btnRemove, &QToolButton::clicked, this, &MainWindow::breakRemoveSelected);
    connect(btnEnable, &QToolButton::clicked, [this, btnEnable, itemAddr](bool checked) {
        uint32_t addr = static_cast<uint32_t>(hex2int(itemAddr->text()));
        btnEnable->setIcon(checked ? m_iconCheck : m_iconCheckGray);
        debug_watch(addr, DBG_MASK_EXEC, checked);
        disasmUpdate();
        memUpdate();
    });

    m_breakpoints->setItem(row, BREAK_NAME_COL, itemLabel);
    m_breakpoints->setItem(row, BREAK_ADDR_COL, itemAddr);
    m_breakpoints->setItem(row, BREAK_ENABLE_COL, itemBreak);
    m_breakpoints->setItem(row, BREAK_REMOVE_COL, itemRemove);
    m_breakpoints->setCellWidget(row, BREAK_REMOVE_COL, btnRemove);
    m_breakpoints->setCellWidget(row, BREAK_ENABLE_COL, btnEnable);

    m_breakpoints->setCurrentCell(row, BREAK_REMOVE_COL);

    if (addrStr != DEBUG_UNSET_ADDR) {
        debug_watch(addr, DBG_MASK_EXEC, enabled);
    }

    if (!m_guiAdd && !m_useSoftCom) {
        disasmUpdate();
        memUpdate();
    }

    m_prevBreakAddr = addrStr;
    m_breakpoints->blockSignals(false);

    if (m_useSoftCom) {
        ui->lcd->setFocus();
    }

    m_breakpoints->setVisible(false);
    m_breakpoints->resizeColumnsToContents();
    m_breakpoints->setVisible(true);
    return true;
}

// ------------------------------------------------
// Ports
// ------------------------------------------------

void MainWindow::portSetPrev(QTableWidgetItem *current, [[maybe_unused]] QTableWidgetItem *previous) {
    if (current == Q_NULLPTR || current->text().isEmpty()) {
        return;
    }

    if (current->column() == PORT_ADDR_COL) {
        m_prevPortAddr = current->text();
    }
}

void MainWindow::portRemoveRow(int row) const {
    uint16_t port = static_cast<uint16_t>(hex2int(m_ports->item(row, PORT_ADDR_COL)->text()));
    debug_ports(port, ~DBG_MASK_NONE, false);
    m_ports->removeRow(row);
}

void MainWindow::portRemoveSelected() {
    for (int row = 0; row < m_ports->rowCount(); row++){
        if (sender() == m_ports->cellWidget(row, PORT_REMOVE_COL)) {
            portRemoveRow(row);
            break;
        }
    }
}

void MainWindow::portPopulate(int currRow) const {
    uint16_t port = static_cast<uint16_t>(hex2int(m_ports->item(currRow, PORT_ADDR_COL)->text()));
    uint8_t read = static_cast<uint8_t>(port_peek_byte(port));

    m_ports->item(currRow, PORT_VALUE_COL)->setText(int2hex(read, 2));
}

void MainWindow::portAddSlot() {
    portAdd(0, DBG_MASK_NONE, true);
}

bool MainWindow::portAdd(uint16_t port, int mask, bool unset) {
    const int row = m_ports->rowCount();
    QString portStr;
    uint8_t data = 0;

    if (unset) {
        portStr = DEBUG_UNSET_PORT;
    } else {
        portStr = int2hex(port, 4).toUpper();
        if (guiDebug) {
            data = port_peek_byte(port);
        }
    }

    // return if port is already set
    for (int i = 0; i < row; i++) {
        if (m_ports->item(i, PORT_ADDR_COL)->text() == portStr) {
            if (portStr != DEBUG_UNSET_PORT) {
                return false;
            }
        }
    }

    m_ports->setRowCount(row + 1);
    m_ports->blockSignals(true);

    QToolButton *btnRemove = new QToolButton;
    btnRemove->setIcon(m_iconRemove);

    QToolButton *btnRead = new QToolButton;
    btnRead->setIcon((mask & DBG_MASK_PORT_READ) ? m_iconCheck : m_iconCheckGray);
    btnRead->setCheckable(true);
    btnRead->setChecked(mask & DBG_MASK_PORT_READ);

    QToolButton *btnWrite = new QToolButton;
    btnWrite->setIcon((mask & DBG_MASK_PORT_WRITE) ? m_iconCheck : m_iconCheckGray);
    btnWrite->setCheckable(true);
    btnWrite->setChecked(mask & DBG_MASK_PORT_WRITE);

    QToolButton *btnFreeze = new QToolButton;
    btnFreeze->setIcon((mask & DBG_MASK_PORT_FREEZE) ? m_iconCheck : m_iconCheckGray);
    btnFreeze->setCheckable(true);
    btnFreeze->setChecked(mask & DBG_MASK_PORT_FREEZE);

    QTableWidgetItem *itemAddr = new QTableWidgetItem(portStr);
    QTableWidgetItem *itemData = new QTableWidgetItem(int2hex(data, 2));
    QTableWidgetItem *itemRead = new QTableWidgetItem;
    QTableWidgetItem *itemWrite = new QTableWidgetItem;
    QTableWidgetItem *itemFreeze = new QTableWidgetItem;
    QTableWidgetItem *itemRemove = new QTableWidgetItem;

    connect(btnRemove, &QToolButton::clicked, this, &MainWindow::portRemoveSelected);
    connect(btnRead, &QToolButton::clicked, [this, btnRead, itemRead](bool checked) { btnRead->setIcon(checked ? m_iconCheck : m_iconCheckGray); portModified(itemRead); });
    connect(btnWrite, &QToolButton::clicked, [this, btnWrite, itemWrite](bool checked) { btnWrite->setIcon(checked ? m_iconCheck : m_iconCheckGray); portModified(itemWrite); });
    connect(btnFreeze, &QToolButton::clicked, [this, btnFreeze, itemFreeze](bool checked) { btnFreeze->setIcon(checked ? m_iconCheck : m_iconCheckGray); portModified(itemFreeze); });

    m_ports->setItem(row, PORT_ADDR_COL, itemAddr);
    m_ports->setItem(row, PORT_VALUE_COL, itemData);
    m_ports->setItem(row, PORT_READ_COL, itemRead);
    m_ports->setItem(row, PORT_WRITE_COL, itemWrite);
    m_ports->setItem(row, PORT_FREEZE_COL, itemFreeze);
    m_ports->setItem(row, PORT_REMOVE_COL, itemRemove);
    m_ports->setCellWidget(row, PORT_REMOVE_COL, btnRemove);
    m_ports->setCellWidget(row, PORT_READ_COL, btnRead);
    m_ports->setCellWidget(row, PORT_WRITE_COL, btnWrite);
    m_ports->setCellWidget(row, PORT_FREEZE_COL, btnFreeze);

    m_ports->selectRow(row);
    m_prevPortAddr = portStr;
    m_ports->blockSignals(false);
    m_ports->setVisible(false);
    m_ports->resizeColumnsToContents();
    m_ports->setVisible(true);
    return true;
}

int MainWindow::portGetMask(int row) const {
    unsigned int mask = 0;
    if (static_cast<QAbstractButton *>(m_ports->cellWidget(row, PORT_READ_COL))->isChecked()) {
        mask |= DBG_MASK_PORT_READ;
    }
    if (static_cast<QAbstractButton *>(m_ports->cellWidget(row, PORT_WRITE_COL))->isChecked()) {
        mask |= DBG_MASK_PORT_WRITE;
    }
    if (static_cast<QAbstractButton *>(m_ports->cellWidget(row, PORT_FREEZE_COL))->isChecked()) {
        mask |= DBG_MASK_PORT_FREEZE;
    }
    return mask;
}

void MainWindow::portModified(QTableWidgetItem *item) {
    if (item == Q_NULLPTR) {
        return;
    }

    int row = item->row();
    int col = item->column();

    if (col == PORT_READ_COL || col == PORT_WRITE_COL || col == PORT_FREEZE_COL) {
        uint16_t port = static_cast<uint16_t>(hex2int(m_ports->item(row, PORT_ADDR_COL)->text()));
        unsigned int mask = DBG_MASK_NONE;

        if (col == PORT_READ_COL) {   // Break on read
            mask = DBG_MASK_PORT_READ;
        }
        if (col == PORT_WRITE_COL) {  // Break on write
            mask = DBG_MASK_PORT_WRITE;
        }
        if (col == PORT_FREEZE_COL) { // Freeze
            mask = DBG_MASK_PORT_FREEZE;
        }
        debug_ports(port, mask, static_cast<QAbstractButton *>(m_ports->cellWidget(row, col))->isChecked());
    } else if (col == PORT_ADDR_COL) {
        std::string s = item->text().toUpper().toStdString();
        int mask;

        if (isNotValidHex(s) || s.length() > 4) {
            item->setText(m_prevPortAddr);
            return;
        }

        uint16_t port = static_cast<uint16_t>(hex2int(QString::fromStdString(s)));
        uint8_t data = port_peek_byte(port);
        QString portStr = int2hex(port, 4);

        m_ports->blockSignals(true);

        // return if port is already set
        for (int i=0; i<m_ports->rowCount(); i++) {
            if (m_ports->item(i, PORT_ADDR_COL)->text() == portStr && i != row) {
                item->setText(m_prevPortAddr);
                m_ports->blockSignals(false);
                return;
            }
        }

        if (m_prevPortAddr != DEBUG_UNSET_PORT) {
            debug_ports(hex2int(m_prevPortAddr), ~DBG_MASK_NONE, false);
        }

        mask = portGetMask(row);
        debug_ports(port, mask, true);
        item->setText(portStr);
        m_ports->item(row, PORT_VALUE_COL)->setText(int2hex(data, 2));
    } else if (col == PORT_VALUE_COL) {
        if (m_ports->item(row, PORT_ADDR_COL)->text() != DEBUG_UNSET_PORT) {
            uint8_t pdata = static_cast<uint8_t>(hex2int(item->text()));
            uint16_t port = static_cast<uint16_t>(hex2int(m_ports->item(row, PORT_ADDR_COL)->text()));

            port_poke_byte(port, pdata);
            item->setText(int2hex(port_peek_byte(port), 2));
        }
    }
    m_ports->blockSignals(false);
}

// ------------------------------------------------
// Watchpoints
// ------------------------------------------------

void MainWindow::watchSetPrev(QTableWidgetItem *current, [[maybe_unused]] QTableWidgetItem *previous) {
    if (current == Q_NULLPTR || current->text().isEmpty()) {
        return;
    }

    if (current->column() == WATCH_LOW_COL) {
        m_prevWatchLow = current->text();
    }
    if (current->column() == WATCH_HIGH_COL) {
        m_prevWatchHigh = current->text();
    }
}

void MainWindow::watchRemoveRow(int row) {
    if (watchIsCount(row)) {
        watchReleaseCount(row);
    } else if (m_watchpoints->item(row, WATCH_LOW_COL)->text() != DEBUG_UNSET_ADDR &&
        m_watchpoints->item(row, WATCH_HIGH_COL)->text() != DEBUG_UNSET_ADDR) {
        uint32_t low = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_LOW_COL)->text()));
        uint32_t high = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_HIGH_COL)->text()));

        for (uint32_t addr = low; addr <= high; addr++) {
            debug_watch(addr, DBG_MASK_READ | DBG_MASK_WRITE, false);
        }

        if (!m_guiAdd && !m_useSoftCom) {
            disasmUpdate();
            memUpdate();
        }
    }
    m_watchpoints->removeRow(row);
    watchUpdateHitColumnVisibility();
    watchUpdate();
}

void MainWindow::watchRemoveSelected() {
    for (int row = 0; row < m_watchpoints->rowCount(); row++){
        if (sender() == m_watchpoints->cellWidget(row, WATCH_REMOVE_COL)) {
            watchRemoveRow(row);
            break;
        }
    }
}

void MainWindow::watchRemove(uint32_t address) {
    for (int row = 0; row < m_watchpoints->rowCount(); row++) {
        uint32_t test = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_LOW_COL)->text()));
        if (address == test) {
            watchRemoveRow(row);
            break;
        }
    }
}

void MainWindow::contextWatchpoint(const QPoint &posa) {
    QTableWidgetItem *item = m_watchpoints->itemAt(posa);
    if (item == Q_NULLPTR) {
        return;
    }

    if (item->column() == WATCH_HITS_COL && watchIsCount(item->row())) {
        QMenu menu;
        QAction *reset = menu.addAction(tr("Reset Hit Count"));
        if (menu.exec(m_watchpoints->viewport()->mapToGlobal(posa)) == reset) {
            watchResetHitCount(item->row());
        }
        return;
    }

    if ((item->column() != WATCH_LOW_COL && item->column() != WATCH_HIGH_COL) ||
        item->text() == DEBUG_UNSET_ADDR) {
        return;
    }

    bool ok = false;
    uint32_t address = item->text().toUInt(&ok, 16);
    if (!ok) {
        return;
    }

    QMenu menu;
    QAction *gotoDisasm = gotoDisasmAction(&menu);
    QAction *gotoMem = gotoMemAction(&menu);

    QAction *selected = menu.exec(m_watchpoints->viewport()->mapToGlobal(posa));
    if (selected == gotoDisasm) {
        debugForce();
        gotoDisasmAddr(address);
    } else if (selected == gotoMem) {
        debugForce();
        gotoMemAddr(address);
    }
}

void MainWindow::watchAddGuiR() {
    m_watchGUIMask = DBG_MASK_READ;
    watchAddGui();
}

void MainWindow::watchAddGuiW() {
    m_watchGUIMask = DBG_MASK_WRITE;
    watchAddGui();
}

void MainWindow::watchAddGuiRW() {
    m_watchGUIMask = DBG_MASK_READ | DBG_MASK_WRITE;
    watchAddGui();
}

void MainWindow::watchAddGui() {
    int mask = m_watchGUIMask;
    uint32_t addr = static_cast<uint32_t>(hex2int(m_disasm->getSelectedAddr()));

    QTextCursor c = m_disasm->textCursor();
    c.setCharFormat(m_disasm->currentCharFormat());

    m_guiAdd = true;

    watchAdd(watchNextLabel(), addr, addr, mask, true, false);

    m_guiAdd = false;

    int32_t base = disasm.base;
    int32_t next = disasm.next;

    disasm.base = static_cast<int32_t>(addr);
    disasm.highlight.watchR = false;
    disasm.highlight.watchW = false;
    disasmGet();

    disasm.base = base;
    disasm.next = next;

    c.movePosition(QTextCursor::StartOfLine, QTextCursor::MoveAnchor);
    c.setPosition(c.position() + 7, QTextCursor::MoveAnchor);
    c.deleteChar();

    // mark read
    if (disasm.highlight.watchR) {
        c.insertHtml(QStringLiteral("<b><font color='#008000'>R</font></b>"));
    } else {
        c.insertText(QStringLiteral(" "));
    }

    c.movePosition(QTextCursor::StartOfLine, QTextCursor::MoveAnchor);
    c.setPosition(c.position()+8, QTextCursor::MoveAnchor);
    c.deleteChar();

    // mark write
    if (disasm.highlight.watchW) {
        c.insertHtml(QStringLiteral("<b><font color='#808000'>W</font></b>"));
    } else {
        c.insertText(QStringLiteral(" "));
    }

    if (m_disasm->labelCheck()) {
        disasmUpdate();
        memUpdate();
    }
}

void MainWindow::watchAddSlot() {
    watchAdd(watchNextLabel(), 0, 0, DBG_MASK_READ | DBG_MASK_WRITE, false, true);
}

bool MainWindow::watchIsCount(int row) const {
    if (row < 0 || row >= m_watchpoints->rowCount()) {
        return false;
    }
    const auto *button = qobject_cast<QAbstractButton *>(m_watchpoints->cellWidget(row, WATCH_COUNT_COL));
    return button && button->isChecked();
}

void MainWindow::watchReleaseCount(int row) {
    QTableWidgetItem *itemHits = m_watchpoints->item(row, WATCH_HITS_COL);
    if (!itemHits) {
        return;
    }
    const QVariant address = itemHits->data(WatchHitAddressRole);
    if (address.isValid()) {
        emu.hitCounter(EmuThread::HitCounterOperation::Remove, address.toUInt());
    }
    itemHits->setData(WatchHitAddressRole, QVariant());
    itemHits->setData(WatchHitBaselineRole, QVariant());
}

bool MainWindow::watchMoveCount(int row, const QString &addressText) {
    QTableWidgetItem *itemHits = m_watchpoints->item(row, WATCH_HITS_COL);
    if (!itemHits) {
        return false;
    }

    const QVariant oldAddressData = itemHits->data(WatchHitAddressRole);
    const uint64_t oldBaseline = itemHits->data(WatchHitBaselineRole).toULongLong();
    if (addressText == DEBUG_UNSET_ADDR) {
        watchReleaseCount(row);
        itemHits->setText(QString());
        return true;
    }

    bool ok = false;
    const uint32_t address = addressText.toUInt(&ok, 16) & 0xFFFFFF;
    if (!ok) {
        return false;
    }
    if (oldAddressData.isValid() && oldAddressData.toUInt() == address) {
        return true;
    }

    EmuThread::HitCounterResult added = emu.hitCounter(EmuThread::HitCounterOperation::Add, address);
    if (!added.success && oldAddressData.isValid()) {
        /* At the native counter limit, moving this row can first free its old slot. */
        emu.hitCounter(EmuThread::HitCounterOperation::Remove, oldAddressData.toUInt());
        added = emu.hitCounter(EmuThread::HitCounterOperation::Add, address);
        if (!added.success) {
            const auto restored = emu.hitCounter(EmuThread::HitCounterOperation::Add, oldAddressData.toUInt());
            if (restored.success) {
                itemHits->setData(WatchHitAddressRole, oldAddressData);
                itemHits->setData(WatchHitBaselineRole, static_cast<qulonglong>((std::min)(oldBaseline, restored.value)));
            } else {
                itemHits->setData(WatchHitAddressRole, QVariant());
                itemHits->setData(WatchHitBaselineRole, QVariant());
            }
            return false;
        }
    } else if (!added.success) {
        return false;
    } else if (oldAddressData.isValid()) {
        emu.hitCounter(EmuThread::HitCounterOperation::Remove, oldAddressData.toUInt());
    }

    itemHits->setData(WatchHitAddressRole, address);
    itemHits->setData(WatchHitBaselineRole, static_cast<qulonglong>(added.value));
    itemHits->setText(QStringLiteral("0"));
    return true;
}

bool MainWindow::watchSetCount(int row, bool enabled) {
    auto *btnCount = qobject_cast<QToolButton *>(m_watchpoints->cellWidget(row, WATCH_COUNT_COL));
    auto *btnRead = qobject_cast<QToolButton *>(m_watchpoints->cellWidget(row, WATCH_READ_COL));
    auto *btnWrite = qobject_cast<QToolButton *>(m_watchpoints->cellWidget(row, WATCH_WRITE_COL));
    QTableWidgetItem *itemLow = m_watchpoints->item(row, WATCH_LOW_COL);
    QTableWidgetItem *itemHigh = m_watchpoints->item(row, WATCH_HIGH_COL);
    QTableWidgetItem *itemHits = m_watchpoints->item(row, WATCH_HITS_COL);
    if (!btnCount || !btnRead || !btnWrite || !itemLow || !itemHigh || !itemHits) {
        return false;
    }

    if (enabled) {
        if (!watchMoveCount(row, itemLow->text())) {
            btnCount->setChecked(false);
            btnCount->setIcon(m_iconCheckGray);
            showStatusMsg(tr("Unable to enable the hit counter"));
            return false;
        }

        /* Count is exclusive with range watchpoints, so remove this row's old range first. */
        if (itemLow->text() != DEBUG_UNSET_ADDR && itemHigh->text() != DEBUG_UNSET_ADDR) {
            const uint32_t low = static_cast<uint32_t>(hex2int(itemLow->text()));
            const uint32_t high = static_cast<uint32_t>(hex2int(itemHigh->text()));
            for (uint32_t address = low; address <= high; ++address) {
                debug_watch(address, DBG_MASK_READ | DBG_MASK_WRITE, false);
            }
        }

        btnRead->setChecked(false);
        btnRead->setIcon(m_iconCheckGray);
        btnWrite->setChecked(false);
        btnWrite->setIcon(m_iconCheckGray);
        btnCount->setChecked(true);
        btnCount->setIcon(m_iconCheck);
        itemHigh->setText(itemLow->text());
        itemHigh->setFlags(itemHigh->flags() & ~(Qt::ItemIsEditable | Qt::ItemIsEnabled));
    } else {
        watchReleaseCount(row);
        btnCount->setChecked(false);
        btnCount->setIcon(m_iconCheckGray);
        itemHigh->setFlags(itemHigh->flags() | Qt::ItemIsEditable | Qt::ItemIsEnabled);
        itemHits->setText(QString());
    }

    watchUpdateHitColumnVisibility();
    return true;
}

void MainWindow::watchUpdateHitColumnVisibility() {
    bool visible = false;
    for (int row = 0; row < m_watchpoints->rowCount(); ++row) {
        if (watchIsCount(row)) {
            visible = true;
            break;
        }
    }
    m_watchpoints->setColumnHidden(WATCH_HITS_COL, !visible);
    if (visible) {
        if (!m_watchHitTimer.isActive()) {
            m_watchHitTimer.start();
        }
    } else {
        m_watchHitTimer.stop();
    }
}

void MainWindow::watchRefreshHitCounts() {
    if (m_watchpoints->isColumnHidden(WATCH_HITS_COL)) {
        return;
    }
    const auto snapshot = emu.hitCounter(EmuThread::HitCounterOperation::Snapshot);
    if (!snapshot.success) {
        return;
    }

    QHash<uint32_t, uint64_t> counts;
    counts.reserve(snapshot.counters.size());
    for (const debug_hit_counter_snapshot_t &counter : snapshot.counters) {
        counts.insert(counter.address, counter.count);
    }

    for (int row = 0; row < m_watchpoints->rowCount(); ++row) {
        if (!watchIsCount(row)) {
            continue;
        }
        QTableWidgetItem *itemHits = m_watchpoints->item(row, WATCH_HITS_COL);
        const QVariant address = itemHits->data(WatchHitAddressRole);
        if (!address.isValid() || !counts.contains(address.toUInt())) {
            continue;
        }
        const uint64_t count = counts.value(address.toUInt());
        const uint64_t baseline = itemHits->data(WatchHitBaselineRole).toULongLong();
        itemHits->setText(QString::number(count >= baseline ? count - baseline : 0));
    }
}

void MainWindow::watchResetHitCount(int row) {
    if (!watchIsCount(row)) {
        return;
    }
    QTableWidgetItem *itemHits = m_watchpoints->item(row, WATCH_HITS_COL);
    const QVariant address = itemHits->data(WatchHitAddressRole);
    if (!address.isValid()) {
        return;
    }
    const auto current = emu.hitCounter(EmuThread::HitCounterOperation::Read, address.toUInt());
    if (current.success) {
        itemHits->setData(WatchHitBaselineRole, static_cast<qulonglong>(current.value));
        itemHits->setText(QStringLiteral("0"));
    }
}

void MainWindow::watchUpdate() {

    // this is needed in the case of overlapping address spaces
    for (int row = 0; row < m_watchpoints->rowCount(); row++) {
        if (!watchIsCount(row) &&
            m_watchpoints->item(row, WATCH_LOW_COL)->text() != DEBUG_UNSET_ADDR &&
            m_watchpoints->item(row, WATCH_HIGH_COL)->text() != DEBUG_UNSET_ADDR) {
            uint32_t low = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_LOW_COL)->text()));
            uint32_t high = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_HIGH_COL)->text()));
            int mask = watchGetMask(row);

            for (uint32_t addr = low; addr <= high; addr++) {
                debug_watch(addr, mask, true);
            }
        }
    }

    if (!m_guiAdd && !m_useSoftCom) {
        disasmUpdate();
        memUpdate();
    }
}

void MainWindow::watchUpdateRow(QTableWidgetItem *itemLow, QTableWidgetItem *itemHigh) {

    // this is needed in the case of overlapping address spaces
    if (itemLow->text() != DEBUG_UNSET_ADDR && itemHigh->text() != DEBUG_UNSET_ADDR) {
        uint32_t low = static_cast<uint32_t>(hex2int(itemLow->text()));
        uint32_t high = static_cast<uint32_t>(hex2int(itemHigh->text()));

        for (uint32_t addr = low; addr <= high; addr++) {
            debug_watch(addr, DBG_MASK_READ | DBG_MASK_WRITE, false);
        }
    }

    watchUpdate();
}

bool MainWindow::watchAdd(const QString& label, uint32_t low, uint32_t high, int mask, bool toggle, bool unset) {
    const int row = m_watchpoints->rowCount();
    const bool count = mask & DBG_MASK_COUNT;
    QString lowStr;
    QString highStr;
    QString watchLen;

    if (unset) {
        lowStr = DEBUG_UNSET_ADDR;
        highStr = DEBUG_UNSET_ADDR;
    } else {
        lowStr = int2hex((low &= 0xFFFFFF), 6).toUpper();
        highStr = count ? lowStr : int2hex((high &= 0xFFFFFF), 6).toUpper();
    }

    // return if address is already set
    for (int i = 0; i < row; i++) {
        if (m_watchpoints->item(i, WATCH_LOW_COL)->text() == lowStr &&
            m_watchpoints->item(i, WATCH_HIGH_COL)->text() == highStr) {
            if (lowStr != DEBUG_UNSET_ADDR && highStr != DEBUG_UNSET_ADDR) {
                if (!m_useSoftCom) {
                    m_watchpoints->selectRow(i);
                    if (toggle) {
                        watchRemoveRow(i);
                    }
                } else {
                    ui->lcd->setFocus();
                }
                return false;
            }
        }
    }

    m_watchpoints->blockSignals(true);

    QToolButton *button = new QToolButton();
    button->setIcon(m_iconRemove);
    connect(button, &QToolButton::clicked, this, &MainWindow::watchRemoveSelected);

    QTableWidgetItem *itemLabel = new QTableWidgetItem(label);
    QTableWidgetItem *itemLow = new QTableWidgetItem(lowStr);
    QTableWidgetItem *itemHigh = new QTableWidgetItem(highStr);
    QTableWidgetItem *itemRead = new QTableWidgetItem;
    QTableWidgetItem *itemWrite = new QTableWidgetItem;
    QTableWidgetItem *itemCount = new QTableWidgetItem;
    QTableWidgetItem *itemRemove = new QTableWidgetItem;
    QTableWidgetItem *itemHits = new QTableWidgetItem;
    itemHits->setFlags(itemHits->flags() & ~Qt::ItemIsEditable);
    itemHits->setTextAlignment(Qt::AlignRight | Qt::AlignVCenter);

    QToolButton *btnRead = new QToolButton;
    btnRead->setIcon(!count && (mask & DBG_MASK_READ) ? m_iconCheck : m_iconCheckGray);
    btnRead->setCheckable(true);
    btnRead->setChecked(!count && (mask & DBG_MASK_READ));

    QToolButton *btnWrite = new QToolButton;
    btnWrite->setIcon(!count && (mask & DBG_MASK_WRITE) ? m_iconCheck : m_iconCheckGray);
    btnWrite->setCheckable(true);
    btnWrite->setChecked(!count && (mask & DBG_MASK_WRITE));

    QToolButton *btnCount = new QToolButton;
    btnCount->setIcon(m_iconCheckGray);
    btnCount->setCheckable(true);

    connect(btnRead, &QToolButton::clicked, [this, btnRead, btnCount, itemLow, itemHigh](bool checked) {
        if (checked && btnCount->isChecked()) {
            watchSetCount(itemLow->row(), false);
        }
        btnRead->setIcon(checked ? m_iconCheck : m_iconCheckGray);
        watchUpdateRow(itemLow, itemHigh);
    });
    connect(btnWrite, &QToolButton::clicked, [this, btnWrite, btnCount, itemLow, itemHigh](bool checked) {
        if (checked && btnCount->isChecked()) {
            watchSetCount(itemLow->row(), false);
        }
        btnWrite->setIcon(checked ? m_iconCheck : m_iconCheckGray);
        watchUpdateRow(itemLow, itemHigh);
    });
    connect(btnCount, &QToolButton::clicked, [this, itemLow](bool checked) {
        if (watchSetCount(itemLow->row(), checked)) {
            watchUpdate();
        }
    });

    m_watchpoints->setRowCount(row + 1);
    m_watchpoints->setItem(row, WATCH_NAME_COL, itemLabel);
    m_watchpoints->setItem(row, WATCH_LOW_COL, itemLow);
    m_watchpoints->setItem(row, WATCH_HIGH_COL, itemHigh);
    m_watchpoints->setItem(row, WATCH_READ_COL, itemRead);
    m_watchpoints->setItem(row, WATCH_WRITE_COL, itemWrite);
    m_watchpoints->setItem(row, WATCH_COUNT_COL, itemCount);
    m_watchpoints->setItem(row, WATCH_REMOVE_COL, itemRemove);
    m_watchpoints->setItem(row, WATCH_HITS_COL, itemHits);
    m_watchpoints->setCellWidget(row, WATCH_REMOVE_COL, button);
    m_watchpoints->setCellWidget(row, WATCH_READ_COL, btnRead);
    m_watchpoints->setCellWidget(row, WATCH_WRITE_COL, btnWrite);
    m_watchpoints->setCellWidget(row, WATCH_COUNT_COL, btnCount);

    if (count && !watchSetCount(row, true)) {
        m_watchpoints->removeRow(row);
        m_watchpoints->blockSignals(false);
        watchUpdateHitColumnVisibility();
        return false;
    }

    m_watchpoints->setCurrentCell(row, WATCH_REMOVE_COL);

    if (!m_guiAdd && !m_useSoftCom) {
        disasmUpdate();
        memUpdate();
    }

    m_prevWatchLow = lowStr;
    m_prevWatchHigh = highStr;
    m_watchpoints->blockSignals(false);

    watchUpdate();

    if (m_useSoftCom) {
        ui->lcd->setFocus();
    }

    m_watchpoints->setVisible(false);
    m_watchpoints->resizeColumnsToContents();
    m_watchpoints->setVisible(true);
    return true;
}

void MainWindow::memUpdate() {
    ramUpdate();
    flashUpdate();
    memDocksUpdate();
}

int MainWindow::watchGetMask(int row) const {
    if (watchIsCount(row)) {
        return DBG_MASK_COUNT;
    }
    int mask = 0;
    if (static_cast<QAbstractButton *>(m_watchpoints->cellWidget(row, WATCH_READ_COL))->isChecked()) {
        mask |= DBG_MASK_READ;
    } else {
        mask |= DBG_MASK_NONE;
    }
    if (static_cast<QAbstractButton *>(m_watchpoints->cellWidget(row, WATCH_WRITE_COL))->isChecked()) {
        mask |= DBG_MASK_WRITE;
    } else {
        mask |= DBG_MASK_NONE;
    }
    return mask;
}

void MainWindow::watchModified(QTableWidgetItem *item) {
    if (item == Q_NULLPTR) {
        return;
    }

    int row = item->row();
    int col = item->column();
    const bool count = watchIsCount(row);
    QString lowStr;
    QString highStr;
    uint32_t addr;

    m_watchpoints->blockSignals(true);

    if (col == WATCH_NAME_COL) {
        updateLabels();
    } if (col == WATCH_LOW_COL) {
        std::string s = item->text().toUpper().toStdString();
        QString equate;

        equate = getAddressOfEquate(s);
        if (!equate.isEmpty()) {
            s = equate.toStdString();
            m_watchpoints->blockSignals(true);
            if (m_watchpoints->item(row, WATCH_NAME_COL)->text() == (QStringLiteral("Label") + QString::number(row))) {
                m_watchpoints->item(row, WATCH_NAME_COL)->setText(item->text());
            }
            m_watchpoints->blockSignals(false);
        }

        addr = static_cast<uint32_t>(hex2int(QString::fromStdString(s)));
        highStr = m_watchpoints->item(row, WATCH_HIGH_COL)->text();

        if (isNotValidHex(s) || s.length() > 6 ||
           (!count && highStr != DEBUG_UNSET_ADDR && addr > static_cast<uint32_t>(hex2int(highStr)))) {
            item->setText(m_prevWatchLow);
            m_watchpoints->blockSignals(false);
            return;
        }

        lowStr = int2hex(addr, 6);
        if (count) {
            highStr = lowStr;
        }

        // return if address is already set in this range
        for (int i = 0; i < m_watchpoints->rowCount(); i++) {
            if (m_watchpoints->item(i, WATCH_LOW_COL)->text() == lowStr &&
                m_watchpoints->item(i, WATCH_HIGH_COL)->text() == highStr &&
                i != row) {
                item->setText(m_prevWatchLow);
                m_watchpoints->blockSignals(false);
                return;
            }
        }

        if (count) {
            if (!watchMoveCount(row, lowStr)) {
                item->setText(m_prevWatchLow);
                m_watchpoints->item(row, WATCH_HIGH_COL)->setText(m_prevWatchLow);
                m_watchpoints->blockSignals(false);
                showStatusMsg(tr("Unable to move the hit counter"));
                return;
            }
        } else if (m_prevWatchLow != DEBUG_UNSET_ADDR) {
            uint32_t low = static_cast<uint32_t>(hex2int(m_prevWatchLow));
            uint32_t high = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_HIGH_COL)->text()));

            for (uint32_t watch_addr = low; watch_addr <= high; watch_addr++) {
                debug_watch(watch_addr, DBG_MASK_READ | DBG_MASK_WRITE, false);
            }
        }


        if (count) {
            m_watchpoints->item(row, WATCH_HIGH_COL)->setText(lowStr);
        } else if (highStr == DEBUG_UNSET_ADDR) {
            m_watchpoints->item(row, WATCH_HIGH_COL)->setText(lowStr);
        }
        item->setText(lowStr);
    } else if (col == WATCH_HIGH_COL) {
        if (count) {
            item->setText(m_watchpoints->item(row, WATCH_LOW_COL)->text());
            m_watchpoints->blockSignals(false);
            return;
        }
        std::string s = item->text().toUpper().toStdString();
        QString equate;

        equate = getAddressOfEquate(s);
        if (!equate.isEmpty()) {
            s = equate.toStdString();
            m_watchpoints->blockSignals(true);
            if (m_watchpoints->item(row, WATCH_NAME_COL)->text() == (QStringLiteral("Label") + QString::number(row))) {
                m_watchpoints->item(row, WATCH_NAME_COL)->setText(item->text());
            }
            m_watchpoints->blockSignals(false);
        }

        addr = static_cast<uint32_t>(hex2int(QString::fromStdString(s)));
        lowStr = m_watchpoints->item(row, WATCH_LOW_COL)->text();

        if (isNotValidHex(s) || s.length() > 6 ||
           (lowStr != DEBUG_UNSET_ADDR && addr < static_cast<uint32_t>(hex2int(lowStr)))) {
            item->setText(m_prevWatchLow);
            m_watchpoints->blockSignals(false);
            return;
        }

        highStr = int2hex(addr, 6);

        // return if address is already set in this range
        for (int i = 0; i < m_watchpoints->rowCount(); i++) {
            if (m_watchpoints->item(i, WATCH_HIGH_COL)->text() == highStr &&
                m_watchpoints->item(i, WATCH_LOW_COL)->text() == lowStr &&
                i != row) {
                item->setText(m_prevWatchLow);
                m_watchpoints->blockSignals(false);
                return;
            }
        }

        if (m_prevWatchHigh != DEBUG_UNSET_ADDR) {
            uint32_t low = static_cast<uint32_t>(hex2int(m_watchpoints->item(row, WATCH_LOW_COL)->text()));
            uint32_t high = static_cast<uint32_t>(hex2int(m_prevWatchHigh));

            for (uint32_t watch_addr = low; watch_addr <= high; watch_addr++) {
                debug_watch(watch_addr, DBG_MASK_READ | DBG_MASK_WRITE, false);
            }
        }

        if (lowStr == DEBUG_UNSET_ADDR) {
            m_watchpoints->item(row, WATCH_LOW_COL)->setText(highStr);
        }
        item->setText(highStr);
    }

    m_watchpoints->blockSignals(false);
    disasmUpdate();
    watchUpdate();
}

// ------------------------------------------------
// Battery Status
// ------------------------------------------------

void MainWindow::batterySetCharging(bool checked) {
    control.batteryCharging = checked;
}

void MainWindow::batterySet(int value) const {
    control.setBatteryStatus = static_cast<uint8_t>(value);
    ui->sliderBattery->setValue(value);
    ui->labelBattery->setText(QString::number(value * 20) + "%");
}

// ------------------------------------------------
// Disassembly View
// ------------------------------------------------

void MainWindow::disasmScroll(int value) {
    QScrollBar *v = m_disasm->verticalScrollBar();
    if (value < 0) {
        disasmScrollUp();
    } else if (value >= v->maximum() && disasm.next <= 0xFFFFFF) {
        v->blockSignals(true);
        disasmLine();
        v->setMinimum(m_disasmPaneAddr > 0 ? -1 : 0);
        v->setValue(v->maximum() - 1);
        v->blockSignals(false);
    }
}

void MainWindow::disasmScrollUp() {
    // peek a window of preceding bytes to scan
    static constexpr uint32_t MAX_DATA_SIZE = 0x40;
    uint8_t data[MAX_DATA_SIZE];
    uint32_t target_addr = static_cast<uint32_t>(m_disasmPaneAddr);
    uint32_t base_addr = target_addr >= MAX_DATA_SIZE ? target_addr - MAX_DATA_SIZE : 0;
    uint32_t data_size = target_addr - base_addr;
    for (uint32_t offset = 0; offset < data_size; offset++) {
        data[offset] = mem_peek_byte(base_addr + offset);
    }

    // set up a zdis context to query instruction sizes from the peeked data
    zdis_ctx ctx{};
    ctx.zdis_adl = disasm.adl;
    ctx.zdis_user_ptr = data;
    ctx.zdis_user_size = data_size;
    ctx.zdis_read = [](struct zdis_ctx *ctx, uint32_t addr) {
        return addr < ctx->zdis_user_size ? ctx->zdis_user_ptr[addr] : -1;
    };

    // scan forward through the data and count paths hitting each instruction
    uint16_t hits[MAX_DATA_SIZE + 1] = {0};
    uint32_t best_offset = data_size;
    for (uint32_t offset = 0; offset < data_size; offset++) {
        ctx.zdis_end_addr = offset;
        int8_t size = zdis_inst_size(&ctx);
        // if instruction passed the end of data, skip it
        if (size <= 0) {
            continue;
        }
        // treat as a potential starting point, with more weight based on past execution
        uint16_t hit_this = hits[offset];
        if (hit_this == 0) {
            hit_this = 1;
        }
        hit_this += debug.addr[base_addr + offset] & DBG_INST_START_MARKER ? 1 : 0;
        if (offset + size < data_size) {
            // count paths into next instruction
            hits[offset + size] += hit_this;
        } else {
            // next instruction is current address, track most hits and prefer shorter instrs
            if (hit_this >= hits[best_offset]) {
                best_offset = offset;
            }
        }
    }

    if (best_offset == data_size) {
        // couldn't find matching prior instruction, so repopulate from the previous byte
        disasmUpdateAddr(target_addr - 1, false);
    } else {
        // disassemble one instruction and prepend
        m_disasmPaneAddr = static_cast<int32_t>(base_addr + best_offset);
        int32_t old_next = std::exchange(disasm.next, m_disasmPaneAddr);
        QScrollBar *v = m_disasm->verticalScrollBar();
        v->blockSignals(true);
        disasmLine(true);
        v->setMinimum(m_disasmPaneAddr > 0 ? -1 : 0);
        v->setValue(0);
        v->blockSignals(false);
        disasm.next = old_next;
    }
}

void MainWindow::disasmUpdateRange(int min, int max) {
    QScrollBar *v = m_disasm->verticalScrollBar();
    v->blockSignals(true);
    v->setMinimum(m_disasmPaneAddr > 0 ? -1 : 0);
    v->blockSignals(false);
}

void MainWindow::stackScroll(int value) {
    QScrollBar *v = ui->stackView->verticalScrollBar();
    if (value >= v->maximum()) {
        v->blockSignals(true);
        stackLine();
        v->setValue(ui->stackView->verticalScrollBar()->maximum() - 1);
        v->blockSignals(false);
    }
}

void MainWindow::equatesClear() {
    m_equateFiles.clear();
    disasm.map.clear();
    disasm.reverse.clear();
    disasmUpdate();
}

void MainWindow::updateLabels() {
    for (int row = 0; row < m_watchpoints->rowCount(); row++) {
        QString next = getAddressOfEquate(m_watchpoints->item(row, WATCH_NAME_COL)->text().toUpper().toStdString());
        QString old = m_watchpoints->item(row, WATCH_LOW_COL)->text();
        if (!next.isEmpty() && next != old) {
            // remove old watchpoint and add new one
            m_watchpoints->blockSignals(true);
            if (watchIsCount(row)) {
                if (watchMoveCount(row, next)) {
                    m_watchpoints->item(row, WATCH_LOW_COL)->setText(next);
                    m_watchpoints->item(row, WATCH_HIGH_COL)->setText(next);
                }
            } else {
                const unsigned int mask = watchGetMask(row);
                debug_watch(static_cast<uint32_t>(hex2int(old)), mask, false);
                m_watchpoints->item(row, WATCH_LOW_COL)->setText(next);
                debug_watch(static_cast<uint32_t>(hex2int(next)), mask, true);
            }
            m_watchpoints->blockSignals(false);
        }
    }
    for (int row = 0; row < m_breakpoints->rowCount(); row++) {
        QString next = getAddressOfEquate(m_breakpoints->item(row, BREAK_NAME_COL)->text().toUpper().toStdString());
        QString old = m_breakpoints->item(row, BREAK_ADDR_COL)->text();
        if (!next.isEmpty() && next != old) {
            int mask = breakGetMask(row);
            m_breakpoints->blockSignals(true);
            debug_watch(static_cast<uint32_t>(hex2int(old)), mask, false);
            m_breakpoints->item(row, BREAK_ADDR_COL)->setText(next);
            debug_watch(static_cast<uint32_t>(hex2int(next)), mask, true);
            m_breakpoints->blockSignals(false);
        }
    }
}

void MainWindow::equatesRefresh() {
    disasm.map.clear();
    disasm.reverse.clear();
    markDisasmGotoCompletionsDirty();
    for (QString &file : m_equateFiles) {
        equatesAddFile(file);
    }
    updateLabels();
    disasmUpdate();
}

void MainWindow::equatesAddDialog() {
    QFileDialog dialog(this);

    dialog.setAcceptMode(QFileDialog::AcceptOpen);
    dialog.setFileMode(QFileDialog::ExistingFile);
    dialog.setDirectory(m_dir);

    QStringList extFilters;
    extFilters << tr("Equate files (*.inc *.lab *.map)")
               << tr("All Files (*.*)");
    dialog.setNameFilters(extFilters);

    if (dialog.exec()) {
        m_equateFiles.append(dialog.selectedFiles());
        equatesRefresh();
    }
    m_dir = dialog.directory();
}

void MainWindow::equatesAddFile(const QString &fileName) {
    QFile file(fileName);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        m_equateFiles.removeAll(fileName);
        console(QStringLiteral("[CEmu] Debugger couldn't open this equate file (removed): ") + fileName + "\n", EmuThread::ConsoleErr);
        return;
    }

    QTextStream in(&file);
    QString line;
    if (in.readLineInto(&line) && (line.startsWith(QStringLiteral("Segment")) || line.startsWith(QStringLiteral("Section")))) {
        while ((in.readLineInto(&line) && !line.startsWith(QStringLiteral("Label"))));
        if (!in.readLineInto(&line)) {
            return;
        }
        while (in.readLineInto(&line) && !line.isEmpty()) {
            QStringList split = line.split('=', Qt::SkipEmptyParts);
            equatesAddEquate(split.at(0).simplified(), hex2int(split.at(1).simplified()));
        }
    } else {
        QRegularExpression equatesRegexp(QStringLiteral("^\\h*\\??\\h*([.A-Z_a-z][.\\w]*)\\h*(?::?=|\\h\\.?equ(?!\\d))\\h*([%@$]\\S+|\\d\\S*[boh]?)\\h*(?:;.*)?$"),
                                         QRegularExpression::CaseInsensitiveOption);
        QRegularExpression typedEquatesRegexp(QStringLiteral("^(.*)_([0-9A-F]{6})\t(.*)$"));
        do {
            QRegularExpressionMatch matches = equatesRegexp.match(line);
            if (matches.hasMatch()) {
                QString addrStr = matches.captured(2);
                int base = 10;
                if (addrStr.startsWith('%')) {
                    addrStr.remove(0, 1);
                    base = 2;
                } else if (addrStr.startsWith('@')) {
                    addrStr.remove(0, 1);
                    base = 8;
                } else if (addrStr.startsWith('$')) {
                    addrStr.remove(0, 1);
                    base = 16;
                } else if (addrStr.endsWith('b', Qt::CaseInsensitive)) {
                    addrStr.chop(1);
                    base = 2;
                } else if (addrStr.endsWith('o', Qt::CaseInsensitive)) {
                    addrStr.chop(1);
                    base = 8;
                } else if (addrStr.endsWith('h', Qt::CaseInsensitive)) {
                    addrStr.chop(1);
                    base = 16;
                }
                equatesAddEquate(matches.captured(1), addrStr.toUInt(Q_NULLPTR, base));
                continue;
            }
            matches = typedEquatesRegexp.match(line);
            if (matches.hasMatch()) {
                equatesAddEquate(matches.captured(3), matches.captured(2).toUInt(Q_NULLPTR, 16));
                continue;
            }
        } while (in.readLineInto(&line));
    }

    console(QStringLiteral("[CEmu] Loaded equate file: ") + fileName + QStringLiteral("\n"));

    disasmUpdate();
    updateLabels();
}

void MainWindow::equatesAddEquate(const QString &name, uint32_t address) {
    if (address < 0x80) {
        return;
    }
    if (!equatesAddEquateInternal(name, address)) {
        return;
    }
    markDisasmGotoCompletionsDirty();
    uint8_t *ptr = static_cast<uint8_t *>(phys_mem_ptr(address - 4, 9));
    if (ptr && ptr[4] == 0xC3 && (ptr[0] == 0xC3 || ptr[8] == 0xC3)) { // jump table?
        uint32_t address2  = ptr[5] | ptr[6] << 8 | ptr[7] << 16;
        if (phys_mem_ptr(address2, 1)) {
            if (equatesAddEquateInternal(QStringLiteral("_") + name, address2)) {
                markDisasmGotoCompletionsDirty();
            }
        }
    }
}

bool MainWindow::equatesAddEquateInternal(const QString &name, uint32_t address) {
    auto [mapIter, inserted] = disasm.reverse.emplace(name.toUpper().toStdString(), address);
    if (!inserted) {
        const uint32_t oldAddress = std::exchange(mapIter->second, address);
        if (oldAddress == address) {
            return false;
        }
        auto [addrIt, nameIt] = disasm.map.equal_range(oldAddress);
        for (auto it = addrIt; it != nameIt; ) {
            if (name.compare(QString::fromStdString(it->second), Qt::CaseInsensitive) == 0) {
                it = disasm.map.erase(it);
            } else {
                ++it;
            }
        }
    }
    disasm.map.emplace(address, name.toStdString());
    return true;
}

void MainWindow::disasmUpdate() {
    disasmUpdateAddr(m_disasm->getSelectedAddr().toInt(Q_NULLPTR, 16), true);
}

void MainWindow::disasmUpdateAddr(int base, bool pane) {
    if (!guiDebug) {
        return;
    }
    m_disasmAddr = base;
    m_disasmPane = pane;
    m_disasmOffsetSet = false;
    disasm.adl = adlState(ui->checkADLDisasm->checkState());
    disasm.base = -1;
    disasm.next = m_disasmAddr - ((pane) ? 0x40 : 0);
    if (disasm.next < 0) { disasm.next = 0; }
    int32_t lastAddr = disasm.next + 0x120;
    if (lastAddr > 0xFFFFFF) { lastAddr = 0xFFFFFF; }

    disconnect(m_disasm->verticalScrollBar(), &QScrollBar::valueChanged, this, &MainWindow::disasmScroll);
    m_disasm->clear();
    m_disasm->cursorState(false);
    m_disasm->clearAllHighlights();

    m_disasmPaneAddr = disasm.next;
    while (disasm.next <= lastAddr) {
        disasmLine();
    }

    m_disasm->setTextCursor(m_disasmOffset);
    m_disasm->cursorState(true);
    m_disasm->updateAllHighlights();
    m_disasm->centerCursor();
    connect(m_disasm->verticalScrollBar(), &QScrollBar::valueChanged, this, &MainWindow::disasmScroll);
}

// ------------------------------------------------
// Disassembly navigation history helpers
// ------------------------------------------------

uint32_t MainWindow::currentDisasmAddress() const {
    if (m_prevDisasmAddr) {
        return m_prevDisasmAddr;
    }
    QString sel = m_disasm ? m_disasm->getSelectedAddr() : QString();
    if (!sel.isEmpty()) {
        return static_cast<uint32_t>(hex2int(sel));
    }
    return cpu.registers.PC;
}

void MainWindow::navDisasmEnsureSeeded() {
    if (m_disasmNavIndex == -1) {
        m_disasmNav.reserve(kMaxDisasmHistory);
        // seed with the last PC location and current pane mode so that fully backing out returns to the same stop context
        m_disasmNav.push_back({ currentDisasmAddress(), m_disasmPane });
        m_disasmNavIndex = 0;
    }
}

void MainWindow::navDisasmPush(uint32_t addr, bool pane) {
    if (m_isApplyingDisasmNav) {
        disasmUpdateAddr(static_cast<int>(addr), pane);
        return;
    }
    if (m_disasmNavIndex >= 0 && m_disasmNavIndex < m_disasmNav.size()) {
        const DisasmNavEntry &cur = m_disasmNav[m_disasmNavIndex];
        if (cur.addr == addr && cur.pane == pane) {
            disasmUpdateAddr(static_cast<int>(addr), pane);
            return;
        }
    }
    if (m_disasmNavIndex + 1 < m_disasmNav.size()) {
        m_disasmNav.resize(m_disasmNavIndex + 1);
    }
    if (m_disasmNav.size() >= kMaxDisasmHistory) {
        m_disasmNav.remove(0);
        if (m_disasmNavIndex > 0) { --m_disasmNavIndex; }
    }
    m_disasmNav.push_back({addr, pane});
    m_disasmNavIndex = m_disasmNav.size() - 1;
    m_isApplyingDisasmNav = true;
    disasmUpdateAddr(static_cast<int>(addr), pane);
    m_isApplyingDisasmNav = false;
}

void MainWindow::navDisasmReplace(uint32_t addr, bool pane) {
    if (m_isApplyingDisasmNav) {
        return;
    }
    navDisasmEnsureSeeded();
    if (m_disasmNavIndex < 0) {
        m_disasmNav.push_back({addr, pane});
        m_disasmNavIndex = m_disasmNav.size() - 1;
    } else {
        m_disasmNav[m_disasmNavIndex] = {addr, pane};
    }
}

bool MainWindow::navDisasmBack() {
    if (m_disasmNavIndex > 0) {
        --m_disasmNavIndex;
        const auto &e = m_disasmNav[m_disasmNavIndex];
        m_isApplyingDisasmNav = true;
        disasmUpdateAddr(static_cast<int>(e.addr), e.pane);
        m_isApplyingDisasmNav = false;
        return true;
    }
    return false;
}

bool MainWindow::navDisasmForward() {
    if (m_disasmNavIndex >= 0 && m_disasmNavIndex + 1 < m_disasmNav.size()) {
        ++m_disasmNavIndex;
        const auto &e = m_disasmNav[m_disasmNavIndex];
        m_isApplyingDisasmNav = true;
        disasmUpdateAddr(static_cast<int>(e.addr), e.pane);
        m_isApplyingDisasmNav = false;
        return true;
    }
    return false;
}

void MainWindow::navDisasmClear() {
    m_disasmNav.clear();
    m_disasmNavIndex = -1;
}

// ------------------------------------------------
// Misc
// ------------------------------------------------

void MainWindow::gotoPressed() {
    if (m_gotoAddr.isEmpty()) {
        m_gotoAddr = m_disasm->getSelectedAddr();
    }

    GotoDialog dlg(m_gotoAddr, m_disasmGotoHistory, disasmGotoCompletions(), this);
    if (dlg.exec() == QDialog::Accepted) {
        QString typed = dlg.text().trimmed();
        bool ok = false;
        QString resolved = resolveAddressOrEquate(typed, &ok);
        if (ok) {
            m_gotoAddr = typed;
            // changes are routed through here to make sure history is updated for fwd and back
            gotoDisasmAddr(static_cast<uint32_t>(hex2int(resolved)));

            auto &hist = m_disasmGotoHistory;
            std::erase_if(hist, [&](const QString &s){ return s.compare(typed, Qt::CaseInsensitive) == 0; });
            hist.insert(hist.begin(), typed);
            if (hist.size() > 50) { hist.resize(50); }
        } else {
            QMessageBox::warning(this, MSG_WARNING, tr("Error when reading input string"));
        }
    }
}

void MainWindow::gotoDisasmAddr(uint32_t address) {
    navDisasmEnsureSeeded();
    navDisasmPush(address, false);
    raiseContainingDock(ui->disasm);
    ui->disasm->setFocus();
}

QAction *MainWindow::gotoDisasmAction(QMenu *menu) const {
    QAction *gotoDisasm = menu->addAction(ACTION_GOTO_DISASM_VIEW);
    gotoDisasm->setEnabled(m_uiEditMode || ui->debugDisassemblyWidget->isVisible());
    return gotoDisasm;
}

void MainWindow::gotoMemAddr(uint32_t address) {
    HexWidget *memWidget = gotoMemAddrNoRaise(address);
    if (memWidget != Q_NULLPTR) {
        raiseContainingDock(memWidget);
        memWidget->setFocus();
    }
}

HexWidget *MainWindow::gotoMemAddrNoRaise(uint32_t address) {
    HexWidget *memWidget = m_memWidget;
    bool didGoto = false;
    if (memWidget == Q_NULLPTR && !ui->debugMemoryWidget->isVisible()) {
        memWidget = firstMemWidget();
    }
    if (memWidget == Q_NULLPTR) {
        for (HexWidget *edit : ui->debugMemoryWidget->findChildren<HexWidget*>()) {
            const int offset = static_cast<int>(address - edit->getBase());
            if (offset < edit->getSize()) {
                edit->setOffset(offset);
                edit->setHighlight(static_cast<int>(address));
                memWidget = edit;
                didGoto = true;
                break;
            }
        }
        if (!didGoto) {
            if (m_docksMemory.isEmpty() && m_uiEditMode) {
                addMemDock(randomString(20), 8, true);
            }
            memWidget = firstMemWidget();
        }
    }
    if (memWidget != Q_NULLPTR && !didGoto) {
        memGoto(memWidget, address);
    } else if (memWidget != Q_NULLPTR) {
        memWidget->setHighlight(static_cast<int>(address));
    }
    return memWidget;
}

QAction *MainWindow::gotoMemAction(QMenu *menu, bool vat) const {
    QAction *gotoMem = menu->addAction(vat ? ACTION_GOTO_VAT_MEMORY_VIEW : ACTION_GOTO_MEMORY_VIEW);
    gotoMem->setEnabled(m_uiEditMode || ui->debugMemoryWidget->isVisible() || !m_docksMemory.isEmpty());
    return gotoMem;
}

const QStringList &MainWindow::disasmGotoCompletions() {
    if (!m_disasmGotoCompletionsDirty) {
        return m_disasmGotoCompletions;
    }

    m_disasmGotoCompletionsDirty = false;

    QStringList completions;
    static constexpr std::array kRegisterAliases = {
        "AF"_L1, "HL"_L1, "DE"_L1, "BC"_L1, "IX"_L1, "IY"_L1,
        "AF'"_L1, "HL'"_L1, "DE'"_L1, "BC'"_L1, "SPL"_L1, "SPS"_L1, "PC"_L1
    };

    completions.reserve(static_cast<int>(disasm.map.size() + kRegisterAliases.size()));

    for (const auto &name : disasm.map | std::views::values) {
        const auto qname = QString::fromStdString(name);
        if (!completions.contains(qname, Qt::CaseInsensitive)) {
            completions.append(qname);
        }
    }

    for (const auto alias : kRegisterAliases) {
        if (!completions.contains(alias)) {
            completions.append(QString(alias));
        }
    }

    std::ranges::sort(completions, [](const QString &lhs, const QString &rhs) {
        return lhs.localeAwareCompare(rhs) < 0;
    });

    m_disasmGotoCompletions = std::move(completions);
    return m_disasmGotoCompletions;
}

void MainWindow::markDisasmGotoCompletionsDirty() {
    m_disasmGotoCompletionsDirty = true;
}

void MainWindow::handleCtrlClickText(QPlainTextEdit *edit) {
    if (QApplication::keyboardModifiers().testFlag(Qt::ControlModifier)) {
        bool ok = true;

        edit->blockSignals(true);

        QTextCursor cursor = edit->textCursor();
        cursor.select(QTextCursor::WordUnderCursor);
        edit->setTextCursor(cursor);

        QString equ = getAddressOfEquate(edit->textCursor().selectedText().toUpper().toStdString());
        uint32_t address;

        if (!equ.isEmpty()) {
            address = hex2int(equ);
        } else {
            address = edit->textCursor().selectedText().toUInt(&ok, 16);
        }

        if (ok) {
            debugForce();
            if (QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier)) {
                gotoMemAddr(address);
            } else {
                gotoDisasmAddr(address);
            }
        }

        edit->blockSignals(false);
    }
}

void MainWindow::handleCtrlClickLine(QLineEdit *edit) {
    if (QApplication::keyboardModifiers().testFlag(Qt::ControlModifier)) {
        bool ok = true;

        edit->blockSignals(true);

        uint32_t address = edit->text().toUInt(&ok, 16);

        if (ok) {
            if (QApplication::keyboardModifiers().testFlag(Qt::ShiftModifier)) {
                gotoMemAddr(address);
            } else {
                gotoDisasmAddr(address);
            }
        }

        edit->blockSignals(false);
    }
}

// ------------------------------------------------
// Tooltips
// ------------------------------------------------

struct ActionRec {
    QAction *act;
    unsigned id;
    int which;
};

bool MainWindow::eventFilter(QObject *obj, QEvent *e) {
    if (!guiDebug) {
        return QMainWindow::eventFilter(obj, e);
    }

    // Register watchpoint context menu
    if (e->type() == QEvent::ContextMenu) {
        const QString name = obj->objectName();
        const int regId = regIdFromObjectName(name);

        if (regId >= 0) {
            const auto *ce = static_cast<QContextMenuEvent*>(e);
            QMenu menu(this);

            QVector<ActionRec> recs;

            auto addRegMenu = [&](const unsigned id) {
                const QString regName = kRegIdToName[id];
                QMenu *grp = menu.addMenu(regName);
                const int m = debug_reg_get_mask(id);

                QAction *watchReadAction = grp->addAction(tr("Watch reads"));
                watchReadAction->setCheckable(true);
                watchReadAction->setChecked(m & DBG_MASK_READ);

                QAction *watchWriteAction = grp->addAction(tr("Watch writes"));
                watchWriteAction->setCheckable(true);
                watchWriteAction->setChecked(m & DBG_MASK_WRITE);

                recs.push_back({watchReadAction, id, DBG_MASK_READ});
                recs.push_back({watchWriteAction, id, DBG_MASK_WRITE});
            };

            addRegMenu(static_cast<unsigned>(regId));

            switch (regId) {
                case DBG_REG_AF: addRegMenu(DBG_REG_A); addRegMenu(DBG_REG_F); break;
                case DBG_REG_AFP: addRegMenu(DBG_REG_AP); addRegMenu(DBG_REG_FP); break;
                case DBG_REG_BC: addRegMenu(DBG_REG_B); addRegMenu(DBG_REG_C); break;
                case DBG_REG_BCP: addRegMenu(DBG_REG_BP); addRegMenu(DBG_REG_CP); break;
                case DBG_REG_DE: addRegMenu(DBG_REG_D); addRegMenu(DBG_REG_E); break;
                case DBG_REG_DEP: addRegMenu(DBG_REG_DP); addRegMenu(DBG_REG_EP); break;
                case DBG_REG_HL: addRegMenu(DBG_REG_H); addRegMenu(DBG_REG_L); break;
                case DBG_REG_HLP: addRegMenu(DBG_REG_HP); addRegMenu(DBG_REG_LP); break;
                case DBG_REG_IX: addRegMenu(DBG_REG_IXH); addRegMenu(DBG_REG_IXL); break;
                case DBG_REG_IY: addRegMenu(DBG_REG_IYH); addRegMenu(DBG_REG_IYL); break;
                default: break;
            }

            const QAction *sel = menu.exec(ce->globalPos());
            if (sel) {
                for (const auto & rec : recs) {
                    if (rec.act == sel) {
                        const bool set = rec.act->isChecked();
                        debug_reg_watch(rec.id, rec.which, set);
                        break;
                    }
                }
            }

            e->accept();
            return true;
        }
    }

    // Mouse back/forward in Disassembly view
    if (obj == m_disasm && e->type() == QEvent::MouseButtonPress) {
        auto *me = static_cast<QMouseEvent*>(e);
        if (me->button() == Qt::BackButton) {
            if (navDisasmBack()) { e->accept(); return true; }
        } else if (me->button() == Qt::ForwardButton) {
            if (navDisasmForward()) { e->accept(); return true; }
        }
    }

    if (e->type() == QEvent::MouseButtonPress) {
        QString name = obj->objectName();

        if (name.length() > 3) {
            return QMainWindow::eventFilter(obj, e);
        }

        if (name == QStringLiteral("hl"))  gotoMemAddr(hex2int(ui->hlregView->text()));
        if (name == QStringLiteral("de"))  gotoMemAddr(hex2int(ui->deregView->text()));
        if (name == QStringLiteral("bc"))  gotoMemAddr(hex2int(ui->bcregView->text()));
        if (name == QStringLiteral("ix"))  gotoMemAddr(hex2int(ui->ixregView->text()));
        if (name == QStringLiteral("iy"))  gotoMemAddr(hex2int(ui->iyregView->text()));
        if (name == QStringLiteral("hl_")) gotoMemAddr(hex2int(ui->hl_regView->text()));
        if (name == QStringLiteral("de_")) gotoMemAddr(hex2int(ui->de_regView->text()));
        if (name == QStringLiteral("bc_")) gotoMemAddr(hex2int(ui->bc_regView->text()));
        if (name == QStringLiteral("spl")) gotoMemAddr(hex2int(ui->splregView->text()));
        if (name == QStringLiteral("pc"))  gotoMemAddr(hex2int(ui->pcregView->text()));
    } else if (e->type() == QEvent::MouseMove) {
        QString name = obj->objectName();

        if (name.length() < 4) {
            return QMainWindow::eventFilter(obj, e);
        }

        QLineEdit *widget = static_cast<QLineEdit*>(obj);

        unsigned int num  = widget->text().toUInt(Q_NULLPTR, 16);
        unsigned int num0 = num & 255;
        unsigned int num1 = (num >> 8) & 255;
        unsigned int num2 = (num >> 16) & 255;

        QString t;
        QString val  = QString::number(num);
        QString val0 = QString::number(num0);
        QString val1 = QString::number(num1);
        QString val2 = QString::number(num2);

        if (num  > 0x7FFFFF) {
            val += QStringLiteral("\n\t") + QString::number(static_cast<int32_t>(num | 0xFF000000u));
        }
        if (num0 > 0x7F) {
            val0 += QStringLiteral("\t") + QString::number(static_cast<int8_t>(num0));
        }
        if (num1 > 0x7F) {
            val1 += QStringLiteral("\t") + QString::number(static_cast<int8_t>(num1));
        }
        if (num2 > 0x7F) {
            val2 += QStringLiteral("\t") + QString::number(static_cast<int8_t>(num2));
        }

        if (name == QStringLiteral("afregView"))
            t = QStringLiteral("a:\t") + val1 +
                QStringLiteral("\nf:\t") + val0;
        if (name == QStringLiteral("hlregView"))
            t = QStringLiteral("hl:\t") + val +
                QStringLiteral("\nu:\t") + val2 +
                QStringLiteral("\nh:\t") + val1 +
                QStringLiteral("\nl:\t") + val0;
        if (name == QStringLiteral("deregView"))
            t = QStringLiteral("de:\t") + val +
                QStringLiteral("\nu:\t") + val2 +
                QStringLiteral("\nd:\t") + val1 +
                QStringLiteral("\ne:\t") + val0;
        if (name == QStringLiteral("bcregView"))
            t = QStringLiteral("bc:\t") + val +
                QStringLiteral("\nu:\t") + val2 +
                QStringLiteral("\nb:\t") + val1 +
                QStringLiteral("\nc:\t") + val0;
        if (name == QStringLiteral("ixregView"))
            t = QStringLiteral("ix:\t") + val +
                QStringLiteral("\nixh:\t") + val1 +
                QStringLiteral("\nixl:\t") + val0;
        if (name == QStringLiteral("iyregView"))
            t = QStringLiteral("iy:\t") + val +
                QStringLiteral("\niyh:\t") + val1 +
                QStringLiteral("\niyl:\t") + val0;
        if (name == QStringLiteral("af_regView"))
            t = QStringLiteral("a':\t") + val1 +
                QStringLiteral("\nf':\t") + val0;
        if (name == QStringLiteral("hl_regView"))
            t = QStringLiteral("hl':\t") + val +
            QStringLiteral("\nu':\t") + val2 +
            QStringLiteral("\nh':\t") + val1 +
            QStringLiteral("\nl':\t") + val0;
        if (name == QStringLiteral("de_regView"))
            t = QStringLiteral("de':\t") + val +
                QStringLiteral("\nu':\t") + val2 +
                QStringLiteral("\nd':\t") + val1 +
                QStringLiteral("\ne':\t") + val0;
        if (name == QStringLiteral("bc_regView"))
            t = QStringLiteral("bc':\t") + val +
                QStringLiteral("\nu':\t") + val2 +
                QStringLiteral("\nb':\t") + val1 +
                QStringLiteral("\nc':\t") + val0;
        if (name == QStringLiteral("rregView"))
            t = QStringLiteral("r:\t") + val;

        QToolTip::showText(static_cast<QMouseEvent*>(e)->globalPosition().toPoint(), t, widget, widget->rect());
    }
    return QMainWindow::eventFilter(obj, e);
}

// ------------------------------------------------
// Stack
// ------------------------------------------------

bool MainWindow::adlState(int state) const {
    bool adl = ui->checkADL->isChecked();
    if (state == Qt::Checked) {
        adl = true;
    } else if (state == Qt::Unchecked) {
        adl = false;
    }
    return adl;
}

void MainWindow::stackUpdate() {
    disconnect(ui->stackView->verticalScrollBar(), &QScrollBar::valueChanged, this, &MainWindow::stackScroll);
    ui->stackView->clear();

    m_stackAddr = adlState(ui->checkADLStack->checkState()) ? cpu.registers.SPL : cpu.registers.SPS;

    for (int i = 0; i < 20; i++) {
        stackLine();
    }

    ui->stackView->moveCursor(QTextCursor::Start);
    connect(ui->stackView->verticalScrollBar(), &QScrollBar::valueChanged, this, &MainWindow::stackScroll);
}

void MainWindow::stackLine() {
    int width = adlState(ui->checkADLStack->checkState()) ? 6 : 4;

    QString line = QString(QStringLiteral("<pre><b><font color='#444'>%1</font></b> %2</pre>"))
                   .arg(int2hex(m_stackAddr, width),
                        int2hex(mem_peek_word(m_stackAddr, width == 6), width));
    m_stackAddr = (m_stackAddr + (width >> 1)) & 0xFFFFFF;

    ui->stackView->appendHtml(line);
}

//------------------------------------------------
// TI-OS View
//------------------------------------------------

void MainWindow::osUpdate() {
    if (!m_normalOs) {
        return;
    }

    calc_var_t var;
    QByteArray array;
    QString data;
    QString dataString;

    int index = 0;
    ui->opView->setRowCount(0);
    ui->vatView->setRowCount(0);
    ui->opStack->setRowCount(0);
    ui->fpStack->setRowCount(0);

    QFont monospace = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    monospace.setStyleHint(QFont::Monospace);

    disconnect(ui->fpStack, &QTableWidget::itemChanged, this, &MainWindow::fpModified);
    disconnect(ui->opView, &QTableWidget::itemChanged, this, &MainWindow::opModified);

    for (uint32_t i = 0xD005F8; i < 0xD005F8+77; i += 11) {
        array.clear();
        dataString.clear();

        for (uint32_t j = i; j < i+11; j++) {
            uint8_t ch = mem_peek_byte(j);
            array.append(static_cast<char>(ch));
            if ((ch < 0x20) || (ch > 0x7e)) {
                ch = '.';
            }
            dataString += QChar(ch);
        }

        data_t vect(array.constData(), array.constEnd() - 2);

        QTableWidgetItem *opAddr = new QTableWidgetItem(int2hex(i, 6));
        QTableWidgetItem *opNumber = new QTableWidgetItem(QStringLiteral("OP") + QString::number(index+1));
        QTableWidgetItem *opData = new QTableWidgetItem(QString(array.toHex()));
        QTableWidgetItem *opString = new QTableWidgetItem(dataString);
        QTableWidgetItem *opValue;
        try {
            opValue = new QTableWidgetItem(QString::fromStdString(tivars::TypeHandlers::TH_GenericReal::makeStringFromData(vect)));
        } catch (...) {
            opValue = new QTableWidgetItem(TXT_NAN);
        }
        opNumber->setFlags(opNumber->flags() & ~Qt::ItemIsEditable);
        opAddr->setFlags(opNumber->flags() & ~Qt::ItemIsEditable);

        opAddr->setFont(monospace);
        opNumber->setFont(monospace);
        opData->setFont(monospace);
        opString->setFont(monospace);
        opValue->setFont(monospace);

        ui->opView->setRowCount(index+1);

        ui->opView->setItem(index, OP_ADDR_COL, opAddr);
        ui->opView->setItem(index, OP_NUMBER_COL, opNumber);
        ui->opView->setItem(index, OP_DATA_COL, opData);
        ui->opView->setItem(index, OP_STRING_COL, opString);
        ui->opView->setItem(index, OP_VALUE_COL, opValue);

        index++;
    }

    uint32_t fpBase = mem_peek_word(0xD0258A, true);
    uint32_t fpTop = mem_peek_word(0xD0258D, true);

    index = 0;

    if (fpTop >= fpBase && (fpTop >= 0xD00000 && fpTop < 0xD40000) && (fpBase >= 0xD00000 && fpBase < 0xD40000)) {
        for (uint32_t i = fpTop; i > fpBase; i -= 9) {
            array.clear();
            dataString.clear();

            for (uint32_t j = i; j < i+9; j++) {
                uint8_t ch = mem_peek_byte(j);
                array.append(ch);
                if ((ch < 0x20) || (ch > 0x7e)) {
                    ch = '.';
                }
                dataString += QChar(ch);
            }

            data_t vect(array.constData(), array.constEnd());

            QTableWidgetItem *fpAddr = new QTableWidgetItem(int2hex(i, 6));
            QTableWidgetItem *fpData = new QTableWidgetItem(QString(array.toHex()));
            QTableWidgetItem *fpString = new QTableWidgetItem(dataString);
            QTableWidgetItem *fpValue;
            try {
                fpValue = new QTableWidgetItem(QString::fromStdString(tivars::TypeHandlers::TH_GenericReal::makeStringFromData(vect)));
            } catch(...) {
                fpValue = new QTableWidgetItem(TXT_NAN);
            }
            fpAddr->setFlags(fpAddr->flags() & ~Qt::ItemIsEditable);

            fpAddr->setFont(monospace);
            fpData->setFont(monospace);
            fpString->setFont(monospace);
            fpValue->setFont(monospace);

            ui->fpStack->setRowCount(index+1);

            ui->fpStack->setItem(index, FP_ADDR_COL, fpAddr);
            ui->fpStack->setItem(index, FP_DATA_COL, fpData);
            ui->fpStack->setItem(index, FP_STRING_COL, fpString);
            ui->fpStack->setItem(index, FP_VALUE_COL, fpValue);

            index++;
        }
    } else {
        ui->fpStack->setEnabled(false);
    }

    uint32_t opBase = mem_peek_word(0xD02590, true);
    uint32_t opTop = mem_peek_word(0xD02593, true);

    index = 0;

    if (opTop <= opBase && (opTop >= 0xD00000 && opTop < 0xD40000) && (opBase >= 0xD00000 && opBase < 0xD40000)) {
        for (uint32_t i = opTop; i < opBase; i++) {
            data.clear();
            data.append(int2hex(mem_peek_byte(i), 2));

            QTableWidgetItem *opAddr = new QTableWidgetItem(int2hex(i, 6));
            QTableWidgetItem *opData = new QTableWidgetItem(data);
            opAddr->setFlags(opAddr->flags() & ~Qt::ItemIsEditable);
            opData->setFlags(opData->flags() & ~Qt::ItemIsEditable);

            opAddr->setFont(monospace);
            opData->setFont(monospace);

            ui->opStack->setRowCount(index+1);

            ui->opStack->setItem(index, OPS_ADDR_COL, opAddr);
            ui->opStack->setItem(index, OPS_DATA_COL, opData);

            index++;
        }
    } else {
        ui->opStack->setEnabled(false);
    }

    index = 0;

    vat_search_init(&var);
    while (vat_search_next(&var)) {
        QTableWidgetItem *varAddr = new QTableWidgetItem(int2hex(var.address, 6));
        QTableWidgetItem *varVatAddr = new QTableWidgetItem(int2hex(var.originalVat, 6));
        QTableWidgetItem *varSize = new QTableWidgetItem(int2hex(var.size, 4));
        QTableWidgetItem *varName = new QTableWidgetItem(QString(calc_var_name_to_utf8(var.name, var.namelen, var.named)));
        QTableWidgetItem *varType = new QTableWidgetItem(QString(calc_var_type_names[var.type]));
        QTableWidgetItem *varType1 = new QTableWidgetItem(int2hex(var.type1, 2));
        QTableWidgetItem *varType2 = new QTableWidgetItem(int2hex(var.type2, 2));
        QTableWidgetItem *varVersion = new QTableWidgetItem(int2hex(var.version, 2));

        varAddr->setFont(monospace);
        varVatAddr->setFont(monospace);
        varSize->setFont(monospace);
        varName->setFont(monospace);
        varType->setFont(monospace);
        varType1->setFont(monospace);
        varType2->setFont(monospace);
        varVersion->setFont(monospace);

        ui->vatView->setRowCount(index+1);

        ui->vatView->setItem(index, VAT_ADDR_COL, varAddr);
        ui->vatView->setItem(index, VAT_VAT_ADDR_COL, varVatAddr);
        ui->vatView->setItem(index, VAT_SIZE_COL, varSize);
        ui->vatView->setItem(index, VAT_NAME_COL, varName);
        ui->vatView->setItem(index, VAT_TYPE_COL, varType);
        ui->vatView->setItem(index, VAT_TYPE1_COL, varType1);
        ui->vatView->setItem(index, VAT_TYPE2_COL, varType2);
        ui->vatView->setItem(index, VAT_VERSION_COL, varVersion);

        index++;
    }

    ui->vatView->resizeColumnToContents(VAT_ADDR_COL);
    ui->vatView->resizeColumnToContents(VAT_VAT_ADDR_COL);
    ui->vatView->resizeColumnToContents(VAT_NAME_COL);
    ui->vatView->resizeColumnToContents(VAT_TYPE_COL);
    ui->vatView->resizeColumnToContents(VAT_SIZE_COL);
    ui->vatView->resizeColumnToContents(VAT_TYPE1_COL);
    ui->vatView->resizeColumnToContents(VAT_TYPE2_COL);
    ui->vatView->resizeColumnToContents(VAT_VERSION_COL);

    connect(ui->opView, &QTableWidget::itemChanged, this, &MainWindow::opModified);
    connect(ui->fpStack, &QTableWidget::itemChanged, this, &MainWindow::fpModified);
}

void MainWindow::opModified(QTableWidgetItem *item) const {
    if (item == Q_NULLPTR) {
        return;
    }

    int col = item->column();
    int row = item->row();

    QString txt = item->text();
    QString data;
    QByteArray array;
    uint32_t addr = static_cast<uint32_t>(hex2int(ui->opView->item(row, OP_ADDR_COL)->text()));
    array.resize(11);

    sender()->blockSignals(true);

    if (col == OP_DATA_COL) {
        array.fill(0);
        for (int i = 0; i < 11 && i < txt.length() / 2; i++) {
            array[i] = hex2int(txt.mid(i * 2, 2));
        }
    } else if (col == OP_STRING_COL) {
        array.fill('.');
        for (int i = 0; i < 11 && i < txt.length(); i++) {
            array[i] = txt[i].toLatin1();
        }
    } else if (col == OP_VALUE_COL) {
        array.fill(0);
        try {
            data_t value = tivars::TypeHandlers::TH_GenericReal::makeDataFromString(txt.toStdString());
            for (int i = 0; i < 11 && i < static_cast<int>(value.size()); i++) {
                array[i] = value[i];
            }
        } catch(...) {}
    }

    for (int i = 0; i < 11; i++) {
        mem_poke_byte(addr + i, array[i]);
    }

    array.clear();
    data.clear();

    for (uint32_t j = addr; j < addr + 11; j++) {
        uint8_t ch = mem_peek_byte(j);
        array.append(static_cast<char>(ch));
        if ((ch < 0x20) || (ch > 0x7e)) {
            ch = '.';
        }
        data += QChar(ch);
    }

    data_t vect(array.constData(), array.constEnd() - 2);

    ui->opView->item(row, OP_STRING_COL)->setText(data);
    ui->opView->item(row, OP_DATA_COL)->setText(QString(array.toHex()));
    try {
        ui->opView->item(row, OP_VALUE_COL)->setText(QString::fromStdString(tivars::TypeHandlers::TH_GenericReal::makeStringFromData(vect)));
    } catch(...) {
        ui->opView->item(row, OP_VALUE_COL)->setText(TXT_NAN);
    }

    sender()->blockSignals(false);
}

void MainWindow::fpModified(QTableWidgetItem *item) const {
    if (item == Q_NULLPTR) {
        return;
    }

    int col = item->column();
    int row = item->row();

    QString txt = item->text();
    QString data;
    QByteArray array;
    uint32_t addr = static_cast<uint32_t>(hex2int(ui->fpStack->item(row, FP_ADDR_COL)->text()));
    array.resize(11);

    sender()->blockSignals(true);

    if (col == FP_DATA_COL) {
        array.fill(0);
        for (int i = 0; i < 9 && i < txt.length() / 2; i++) {
            array[i] = hex2int(txt.mid(i * 2, 2));
        }
    } else if (col == FP_STRING_COL) {
        array.fill('.');
        for (int i = 0; i < 9 && i < txt.length(); i++) {
            array[i] = txt[i].toLatin1();
        }
    } else if (col == FP_VALUE_COL) {
        array.fill(0);
        try {
            data_t value = tivars::TypeHandlers::TH_GenericReal::makeDataFromString(txt.toStdString());
            for (int i = 0; i < 9 && i < static_cast<int>(value.size()); i++) {
                array[i] = value[i];
            }
        } catch(...) {}
    }

    for (unsigned int i = 0; i < 9; i++) {
        mem_poke_byte(addr + i, array[i]);
    }

    array.clear();
    data.clear();

    for (uint32_t j = addr; j < addr + 9; j++) {
        uint8_t ch = mem_peek_byte(j);
        array.append(static_cast<char>(ch));
        if ((ch < 0x20) || (ch > 0x7e)) {
            ch = '.';
        }
        data += QChar(ch);
    }

    data_t vect(array.constData(), array.constEnd());

    ui->fpStack->item(row, FP_STRING_COL)->setText(data);
    ui->fpStack->item(row, FP_DATA_COL)->setText(QString(array.toHex()));
    try {
        ui->fpStack->item(row, FP_VALUE_COL)->setText(QString::fromStdString(tivars::TypeHandlers::TH_GenericReal::makeStringFromData(vect)));
    } catch(...) {
        ui->fpStack->item(row, FP_VALUE_COL)->setText(TXT_NAN);
    }

    sender()->blockSignals(false);
}

void MainWindow::contextOp(const QPoint &posa) {
    QTableWidget *obj = static_cast<QTableWidget*>(sender());
    if (!obj->rowCount() || !obj->selectionModel()->isSelected(obj->currentIndex())) {
        return;
    }

    QPoint globalPos = obj->mapToGlobal(posa);

    QString addr = obj->item(obj->selectionModel()->selectedRows().first().row(), OP_ADDR_COL)->text();
    QString data = obj->item(obj->selectionModel()->selectedRows().first().row(), obj->objectName() == QStringLiteral("opView") ? 2 : 1)->text();

    QMenu menu;
    QAction *gotoMem = gotoMemAction(&menu);
    QAction *copyAddr = menu.addAction(ACTION_COPY_ADDR);
    menu.addSeparator();
    QAction *copyData = menu.addAction(ACTION_COPY_DATA);

    QAction *item = menu.exec(globalPos);
    if (item == gotoMem) {
        gotoMemAddr(static_cast<uint32_t>(hex2int(addr)));
    } else if (item == copyAddr) {
        qApp->clipboard()->setText(addr);
    } else if (item == copyData) {
        qApp->clipboard()->setText(data);
    }
}

void MainWindow::contextVat(const QPoint &posa) {
    QTableWidget *obj = static_cast<QTableWidget*>(sender());
    if (!obj->rowCount() || !obj->selectionModel()->isSelected(obj->currentIndex())) {
        return;
    }

    QPoint globalPos = obj->mapToGlobal(posa);

    QString addr = obj->item(obj->selectionModel()->selectedRows().first().row(), VAT_ADDR_COL)->text();
    QString vatAddr = obj->item(obj->selectionModel()->selectedRows().first().row(), VAT_VAT_ADDR_COL)->text();

    QMenu menu;
    QAction *gotoMem = gotoMemAction(&menu);
    QAction *gotoVat = gotoMemAction(&menu, true);
    QAction *gotoDisasm = gotoDisasmAction(&menu);

    QAction *item = menu.exec(globalPos);
    if (item == gotoMem) {
        gotoMemAddr(hex2int(addr));
    } else if (item == gotoVat) {
        gotoMemAddr(hex2int(vatAddr));
    } else if (item == gotoDisasm) {
        gotoDisasmAddr(hex2int(addr) + 4);
    }
}

void MainWindow::memDocksUpdate() const {
    QList<QDockWidget*> docks = findChildren<QDockWidget*>();
    foreach (QDockWidget* dock, docks) {
        if (dock->windowTitle().contains(TXT_MEM_DOCK)) {
            QList<HexWidget*> editChildren = dock->findChildren<HexWidget*>();
            HexWidget *edit = editChildren.first();
            memUpdateEdit(edit);
        }
    }
}

HexWidget *MainWindow::firstMemWidget() {
    if (!m_docksMemory.isEmpty()) {
        QWidget *dock = findChild<QDockWidget*>(m_docksMemory.first());
        if (dock != Q_NULLPTR) {
            return dock->findChild<HexWidget*>();
        }
    }
    return Q_NULLPTR;
}

//------------------------------------------------
// Stepping
//------------------------------------------------

void MainWindow::stepIn() {
    if (!guiDebug) {
        return;
    }

    disconnect(m_shortcutStepIn, &QShortcut::activated, this, &MainWindow::stepIn);

    debugSync();
    debugStep(DBG_STEP_IN);
}

void MainWindow::stepOver() {
    if (!guiDebug) {
        return;
    }

    disconnect(m_shortcutStepOver, &QShortcut::activated, this, &MainWindow::stepOver);

    debugSync();
    debugStep(DBG_STEP_OVER);
}

void MainWindow::stepNext() {
    if (!guiDebug) {
        return;
    }

    disconnect(m_shortcutStepNext, &QShortcut::activated, this, &MainWindow::stepNext);

    debugSync();
    debugStep(DBG_STEP_NEXT);
}

void MainWindow::stepOut() {
    if (!guiDebug) {
        return;
    }

    disconnect(m_shortcutStepOut, &QShortcut::activated, this, &MainWindow::stepOut);

    debugSync();
    debugStep(DBG_STEP_OUT);
}

void MainWindow::stepUntilRet() {
    if (!guiDebug) {
        return;
    }

    disconnect(m_shortcutStepUntilRet, &QShortcut::activated, this, &MainWindow::stepUntilRet);

    debugSync();
    debugStep(DBG_UNTIL_RET);
}

//------------------------------------------------
// Other Functions
//------------------------------------------------

void MainWindow::debugForce() {
    int count = 0;
    if (!guiDebug) {
        debugToggle();
    }
    while (!guiDebug && count < 20) {
        guiDelay(50);
        count++;
    }
}

void MainWindow::addVisualizerDock(const QString &magic, const QString &config) {
    if (m_docksVisualizer.contains(magic)) {
        return;
    }

    m_docksVisualizer.append(magic);
    m_docksVisualizerConfig.append(config);

    DockWidget *dw = new DockWidget(TXT_VISUALIZER_DOCK, this);

    if (m_setup) {
        dw->setFloating(true);
        dw->setGeometry(QStyle::alignedRect(Qt::LeftToRight,
                                            Qt::AlignCenter,
                                            dw->minimumSize(),
                                            qApp->screens().first()->availableGeometry()));
    }

    VisualizerWidget *widget = new VisualizerWidget(this, config);

    connect(widget, &VisualizerWidget::configChanged, [this, widget, magic, dw]{
        int index;
        if ((index = m_docksVisualizer.indexOf(magic)) != -1) {
            m_docksVisualizerConfig[index] = widget->getConfig();
        }
        if (dw->isFloating() && dw->isVisible()) {
            dw->adjustSize();
        }
    });
    connect(dw, &DockWidget::closed, [this, magic]{
        int index;
        if ((index = m_docksVisualizer.indexOf(magic)) != -1) {
            m_docksVisualizer.removeAt(index);
            m_docksVisualizerConfig.removeAt(index);
        }
    });

    dw->setState(m_uiEditMode);
    dw->setAttribute(Qt::WA_DeleteOnClose);
    addDockWidget(Qt::RightDockWidgetArea, dw);
    dw->setObjectName(magic);
    dw->setWidget(widget);

    if (m_setup) {
        dw->show();
        dw->activateWindow();
        dw->raise();
    }
}

void MainWindow::addMemDock(const QString &magic, int bytes, bool ascii) {
    if (m_docksMemory.contains(magic)) {
        return;
    }

    DockWidget *dw;
    dw = new DockWidget(TXT_MEM_DOCK, this);
    dw->setObjectName(magic);
    dw->setState(m_uiEditMode);
    dw->setAttribute(Qt::WA_DeleteOnClose);

    if (m_setup) {
        dw->setFloating(true);
        dw->setGeometry(QStyle::alignedRect(
                            Qt::LeftToRight,
                            Qt::AlignCenter,
                            dw->minimumSize(),
                            qApp->screens().first()->availableGeometry()));
    }

    m_docksMemory.append(magic);
    m_docksMemoryBytes.append(bytes);
    m_docksMemoryAscii.append(ascii);

    QWidget *widget = new QWidget();
    QVBoxLayout *vlayout = new QVBoxLayout();
    QHBoxLayout *hlayout = new QHBoxLayout();
    QPushButton *buttonGoto = new QPushButton(m_iconGoto, tr("Goto"));
    QPushButton *buttonSearch = new QPushButton(m_iconSearch, tr("Search"));
    QToolButton *buttonDimZeros = new QToolButton();
    QToolButton *buttonDimFFs = new QToolButton();
    QToolButton *buttonAscii = new QToolButton();
    QToolButton *buttonSync = new QToolButton();
    buttonDimZeros->setObjectName(QStringLiteral("buttonMemoryDimZeros"));
    buttonDimZeros->setText(QStringLiteral("00"));
    buttonDimZeros->setToolTip(tr("Show zero bytes at half opacity"));
    buttonDimZeros->setCheckable(true);
    buttonDimZeros->setChecked(false);
    buttonDimFFs->setObjectName(QStringLiteral("buttonMemoryDimFFs"));
    buttonDimFFs->setText(QStringLiteral("FF"));
    buttonDimFFs->setToolTip(tr("Show FF bytes at half opacity"));
    buttonDimFFs->setCheckable(true);
    buttonDimFFs->setChecked(false);
    buttonAscii->setCheckable(true);
    buttonAscii->setChecked(ascii);
    buttonAscii->setIcon(m_iconAscii);
    buttonSync->setIcon(m_iconSync);
    buttonAscii->setToolTip(tr("Show ASCII"));
    buttonSync->setToolTip(tr("Sync Changes"));
    QSpacerItem *liveRefreshLeft = new QSpacerItem(0, 20, QSizePolicy::Expanding, QSizePolicy::Maximum);
    QCheckBox *checkLiveRefresh = new QCheckBox(tr("Live refresh"));
    QSpacerItem *liveRefreshRight = new QSpacerItem(0, 20, QSizePolicy::Expanding, QSizePolicy::Maximum);
    QSpinBox *spin = new QSpinBox();
    HexWidget *edit = new HexWidget();

    buttonGoto->setObjectName(QStringLiteral("buttonMemoryGoto"));
    checkLiveRefresh->setObjectName(QStringLiteral("checkMemoryLiveRefresh"));
    checkLiveRefresh->setToolTip(tr("Refresh only the visible memory range while emulation is running"));
    checkLiveRefresh->setChecked(false);

    buttonGoto->setEnabled(true);
    buttonSearch->setEnabled(guiDebug);
    buttonDimZeros->setEnabled(true);
    buttonDimFFs->setEnabled(true);
    buttonAscii->setEnabled(guiDebug);
    buttonSync->setEnabled(guiDebug);
    spin->setEnabled(guiDebug);
    edit->setEnabled(guiDebug);
    edit->setReadOnly(!guiDebug);
    edit->setContextMenuPolicy(Qt::CustomContextMenu);
    edit->setAsciiArea(ascii);
    edit->setScrollable(true);

    m_memWidget = edit;

    connect(edit, &HexWidget::customContextMenuRequested, this, &MainWindow::contextMem);
    connect(buttonSearch, &QPushButton::clicked, [this, edit]{ memSearchEdit(edit); });
    connect(buttonGoto, &QPushButton::clicked, [this, edit]{ memGotoEdit(edit); });
    connect(buttonSync, &QToolButton::clicked, [this, edit]{ memSyncEdit(edit); });
    connect(checkLiveRefresh, &QCheckBox::toggled, this, &MainWindow::setMemLiveRefresh);
    connect(buttonDimZeros, &QToolButton::toggled, edit, &HexWidget::setDimZeroBytes);
    connect(buttonDimFFs, &QToolButton::toggled, edit, &HexWidget::setDimFFBytes);
    connect(buttonAscii, &QToolButton::toggled, [this, edit, magic]{
        memAsciiToggle(edit);
        int index;
        if ((index = m_docksMemory.indexOf(magic)) != -1) {
            m_docksMemoryAscii[index] = edit->getAsciiArea();
        }
    });
    connect(spin, static_cast<void (QSpinBox::*)(int)>(&QSpinBox::valueChanged), [this, edit, magic](int val){
        edit->setBytesPerLine(val);
        int index;
        if ((index = m_docksMemory.indexOf(magic)) != -1) {
            m_docksMemoryBytes[index] = val;
        }
    });
    connect(edit, &HexWidget::focused, [this, edit]{ m_memWidget = edit; });
    connect(dw, &DockWidget::closed, [this, magic]{
        int index;
        if ((index = m_docksMemory.indexOf(magic)) != -1) {
            m_docksMemory.removeAt(index);
            m_docksMemoryBytes.removeAt(index);
            m_docksMemoryAscii.removeAt(index);
            setMemLiveRefresh();
        }
    });

    spin->setMaximum(999);
    spin->setMinimum(1);
    spin->setValue(bytes);

    hlayout->addWidget(buttonGoto);
    hlayout->addWidget(buttonSearch);
    hlayout->addSpacerItem(liveRefreshLeft);
    hlayout->addWidget(checkLiveRefresh);
    hlayout->addSpacerItem(liveRefreshRight);
    hlayout->addWidget(buttonDimZeros);
    hlayout->addWidget(buttonDimFFs);
    hlayout->addWidget(buttonAscii);
    hlayout->addWidget(buttonSync);
    hlayout->addWidget(spin);
    vlayout->addLayout(hlayout);
    vlayout->addWidget(edit);
    widget->setLayout(vlayout);
    dw->setWidget(widget);

    if (guiDebug) {
        memUpdateEdit(edit);
    }

    addDockWidget(Qt::RightDockWidgetArea, dw);

    if (m_setup) {
        dw->show();
        dw->activateWindow();
        dw->raise();
    }
}

void MainWindow::setCalcId() {
    bool ok = true;
    const uint8_t *data = mem.flash.block;
    const uint16_t subSize = 5;
    const uint8_t *contents = nullptr;
    uint32_t offset = 0x3B0001;
    uint32_t size;

    /* Outer field. */
    static const uint16_t path[] = { 0x0330, 0x0400 };

    ok = !cert_field_find_path(data + offset, SIZE_FLASH_SECTOR_64K, path, 2, &contents, &size);

    if (!ok) {
        QMessageBox::warning(this, MSG_WARNING, tr("Cannot locate calculator ID in the certificate. This is usually due to an improper ROM dump. Please try another ROM dump using a physical calculator."));
    } else {
        uint32_t field_offset = contents - mem.flash.block;
        uint8_t *ptr = mem.flash.block + field_offset;
        QByteArray array(reinterpret_cast<const char*>(ptr), subSize);
        QString str = QString(array.toHex());

        QString id = QInputDialog::getText(this, tr("CEmu Change Certificate ID"), tr("Old ID: ") + str, QLineEdit::Normal, Q_NULLPTR, &ok);

        if (ok && id.length() == 10) {
            QByteArray ba = QByteArray::fromHex(id.toLatin1());
            memcpy(ptr, ba.data(), subSize);
        }
    }
}
