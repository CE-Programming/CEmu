#include "utils.h"
#include "ipc.h"
#include "debugger/disasm.h"
#include "../../core/cpu.h"
#include "../../core/os/os.h"
#include "tivars_lib_cpp/tivars_lib_cpp.hpp"

#include <array>
#include <tuple>

#include <QtCore/QDir>
#include <QtCore/QString>
#include <QtCore/QTime>
#include <QtCore/QCoreApplication>
#include <QtCore/QRandomGenerator>
#include <QtWidgets/QApplication>
#include <QtGui/QPalette>
#include <QtGui/QStyleHints>

QString execPath;
QString configPath;

bool guiDebug;
bool guiDebugBasic;
bool guiSend;
bool guiReceive;
bool guiEmuValid = false;
bool guiReset = false;

bool isNotValidHex(const std::string &s) {
    return s.find_first_not_of("0123456789ABCDEF") != std::string::npos || s.empty();
}

bool fileExists(const QString &location) {
    QString path(location);
    path = QDir::toNativeSeparators(path);

    if (path.isEmpty()) {
        return false;
    }

    if (FILE *file = fopen_utf8(path.toStdString().c_str(), "r")) {
        fclose(file);
        return true;
    } else {
        return false;
    }
}

int hex2int(const QString &str) {
    return static_cast<int>(strtol(str.toStdString().c_str(), nullptr, 16));
}

QString int2hex(uint32_t a, uint8_t l) {
    return QString::number(a, 16).rightJustified(l, '0', true).toUpper();
}

QString resolveAddressOrEquate(const QString &input, bool *ok) {
    if (ok) {
        *ok = false;
    }
    QString in = input.toUpper().trimmed();
    if (in.isEmpty()) {
        return {};
    }

    QString addr = getAddressOfEquate(in.toStdString());
    if (!addr.isEmpty()) {
        if (ok) { *ok = true; }
        return addr;
    }

    QString s = in;
    if (s.startsWith('$')) {
        s.remove(0, 1);
    } else if (s.startsWith(QStringLiteral("0X"))) {
        s.remove(0, 2);
    } else if (s.endsWith('H')) {
        s.chop(1);
    }
    if (s.isEmpty() || s.toStdString().find_first_not_of("0123456789ABCDEF") != std::string::npos) {
        return {};
    }

    bool valid = false;
    const uint32_t value = s.toUInt(&valid, 16);
    if (!valid || value > 0xFFFFFF) {
        return {};
    }

    if (ok) { *ok = true; }
    return int2hex(value, 6);
}

std::string calc_var_content_string(const calc_var_t &var) {
    decltype(&tivars::TypeHandlers::TH_TempEqu::makeStringFromData) func;
    // We need to special case some specific temp-equ variables...
    if (var.type == CALC_VAR_TYPE_EQU && var.name[0] == '$') {
        func = &tivars::TypeHandlers::TH_TempEqu::makeStringFromData;
    } else {
        func = std::get<1>(tivars::TIVarType::createFromID(static_cast<uint>(var.type)).getHandlers());
    }
    const options_t opts = (calc_var_is_prog(&var) || var.type == CALC_VAR_TYPE_STRING)
                            ? options_t({ {"prettify", true} }) : options_t();
    return func(data_t(var.data, var.data + var.size), opts, nullptr);
}

int utf8_strlen(const std::string &str) {
    if (str.compare("𝑖") == 0 ||
        str.compare("x̄") == 0 ||
        str.compare("ȳ") == 0) {
        return 1;
    }
    if (str.compare("p̂₂") == 0 ||
        str.compare("p̂₁") == 0) {
        return 2;
    }
    return QString::fromUtf8(str.c_str()).length();
}

bool isRunningInDarkMode() {
    QPalette palette = qApp->palette();
    return palette.window().color().value() < palette.windowText().color().value();
}

bool isSystemInDarkMode() {
#if (QT_VERSION >= QT_VERSION_CHECK(6, 5, 0))
    return qApp->styleHints()->colorScheme() == Qt::ColorScheme::Dark;
#else
    // TODO: handle other OS' way to know if we're running in dark mode
    return isRunningInDarkMode();
#endif
}


QString getAddressOfEquate(const std::string &in) {
    QString value;
    const auto item = disasm.reverse.find(in);
    if (item != disasm.reverse.end()) {
        value = int2hex(item->second, 6);
    } else if (const auto plus = in.rfind("+$"); plus != std::string::npos) {
        const auto base = disasm.reverse.find(in.substr(0, plus));
        if (base == disasm.reverse.end()) return {};
        const auto *function = DebugSymbols::functionAt(disasm.functions, base->second);
        bool ok;
        const uint32_t offset = QString::fromStdString(in.substr(plus + 2)).toUInt(&ok, 16);
        if (ok && function && function->address == base->second && offset < function->functionSize) {
            value = int2hex(base->second + offset, 6);
        }
    } else {
        uint32_t conv = 0xFFFFFFFFu;
        if (in == "AF") {
            conv = cpu.registers.AF;
        } else if (in == "HL") {
            conv = cpu.registers.HL;
        } else if (in == "DE") {
            conv = cpu.registers.DE;
        } else if (in == "BC") {
            conv = cpu.registers.BC;
        } else if (in == "IX") {
            conv = cpu.registers.IX;
        } else if (in == "IY") {
            conv = cpu.registers.IY;
        } else if (in == "AF\'") {
            conv = cpu.registers._AF;
        } else if (in == "HL\'") {
            conv = cpu.registers._HL;
        } else if (in == "DE\'") {
            conv = cpu.registers._DE;
        } else if (in == "BC\'") {
            conv = cpu.registers._BC;
        } else if (in == "SPL") {
            conv = cpu.registers.SPL;
        } else if (in == "SPS") {
            conv = cpu.registers.SPS;
        } else if (in == "PC") {
            conv = cpu.registers.PC;
        }
        if (conv != 0xFFFFFFFFu) {
            value = int2hex(conv, 6);
        }
    }
    return value;
}

void guiDelay(int ms) {
    QTime dt = QTime::currentTime().addMSecs(ms);
    while (QTime::currentTime() < dt) {
        qApp->processEvents();
    }
}

QString sendingROM(QDragEnterEvent *e, bool *value) {
    QString ret;
    if (value) { *value = false; }
    if (e->mimeData()->urls().size() == 1) {
        ret = e->mimeData()->urls().at(0).toLocalFile();
        if (ret.endsWith(QStringLiteral("rom"), Qt::CaseInsensitive)) {
            e->accept();
            if (value) { *value = true; }
        }
    }
    return ret;
}

#ifdef Q_OS_WIN
#include <windows.h>
#include <tchar.h>
#include <psapi.h>
static bool checkProc(DWORD processID) {
    QString processName;

    HANDLE hProcess = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, processID);

    if (hProcess) {
        HMODULE hMod;
        DWORD cbNeeded;
        WCHAR szProcessName[MAX_PATH];

        if (EnumProcessModules(hProcess, &hMod, sizeof(hMod), &cbNeeded)) {
            if(GetModuleBaseNameW(hProcess, hMod, szProcessName, sizeof(szProcessName)/sizeof(WCHAR)) > 0) {
                processName = QString::fromUtf16((char16_t*)szProcessName);
            }
        }
        CloseHandle(hProcess);
    }

    if (!processName.isEmpty()) {
        return true;
    }

    return false;
}
#else
#include <sys/types.h>
#include <csignal>
static bool checkProc(pid_t pid) {
    if (!kill(pid, 0)) {
        return true;
    }
    return false;
}
#endif

bool isProcRunning(pid_t procID) {
#ifdef Q_OS_WIN
    return checkProc(static_cast<DWORD>(procID));
#else
    return checkProc(procID);
#endif
}

QString randomString(const int length) {
   const QString possibleCharacters(QStringLiteral("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789"));

   QString randomString;
   for(int i=0; i<length; ++i) {
       int index = QRandomGenerator::global()->generate() % possibleCharacters.length();
       QChar nextChar = possibleCharacters.at(index);
       randomString.append(nextChar);
   }
   return randomString;
}

QDir appDir() {
    QDir appDir = qApp->applicationDirPath();
#ifdef Q_OS_MACOS
    appDir.cdUp(); // On macOS, the binary is
    appDir.cdUp(); // actually 3 levels deep
    appDir.cdUp(); // in the .app folder
#endif
    return appDir;
}
