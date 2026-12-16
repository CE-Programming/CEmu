#ifndef CEMU_DEBUGGER_SYMBOLS_H
#define CEMU_DEBUGGER_SYMBOLS_H

#include <QList>
#include <QString>

namespace DebugSymbols {

struct Symbol {
    QString name;
    quint32 address;
    quint32 functionSize = 0; // Zero for data, labels and functions of unknown extent.
};

struct ProgramFiles {
    QString obj, map, inc, lab;
};

ProgramFiles companions(const QString &program);
QList<Symbol> readFile(const QString &path, QString &error);

} // namespace DebugSymbols

#endif
