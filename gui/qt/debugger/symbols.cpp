#include "symbols.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTextStream>
#include <QtEndian>

namespace DebugSymbols {

static constexpr quint32 addressSpace = 1u << 24;

QString Symbol::location(quint32 pc) const {
    if (pc == address) return name;
    return name + QStringLiteral("+$") + QString::number(pc - address, 16).toUpper();
}

const Symbol *functionAt(const Functions &functions, quint32 pc) {
    auto it = functions.upperBound(pc);
    if (it == functions.cbegin()) return nullptr;
    --it;
    return pc - it.key() < it->functionSize ? &it.value() : nullptr;
}

// CEdev's final .obj is a little-endian ELF32 executable. Read the fields
// explicitly so this also works on hosts without <elf.h> or aligned accesses.
static QList<Symbol> readElf(QByteArrayView data, QString &error) {
    constexpr quint16 etExec = 2, emZ80 = 220;
    constexpr quint32 symtab = 2, strtab = 3, alloc = 2, executable = 4;
    constexpr quint16 firstReserved = 0xff00, absolute = 0xfff1;
    constexpr quint8 noType = 0, object = 1, function = 2;
    constexpr int sectionSize = 40, symbolSize = 16;
    auto u16 = [](const char *p) { return qFromLittleEndian<quint16>(p); };
    auto u32 = [](const char *p) { return qFromLittleEndian<quint32>(p); };
    const char *header = data.data();
    if (data.size() < 52 || !data.startsWith("\x7f" "ELF\x01\x01\x01") ||
        u16(header + 16) != etExec || u16(header + 18) != emZ80) {
        error = QStringLiteral("Expected a linked Z80 ELF32 executable");
        return {};
    }

    error = QStringLiteral("Invalid ELF section or symbol table");
    const quint32 offset = u32(header + 32);
    const quint16 count = u16(header + 48);
    if (u16(header + 46) != sectionSize || !count ||
        quint64(offset) + count * sectionSize > quint64(data.size())) return {};
    auto section = [&](int index) { return header + offset + index * sectionSize; };
    auto contents = [&](const char *sh) -> QByteArrayView {
        const quint32 start = u32(sh + 16), size = u32(sh + 20);
        if (quint64(start) + size > quint64(data.size())) return {};
        return data.sliced(start, size);
    };

    for (int i = 1; i < count; ++i) {
        const char *sh = section(i);
        if (u32(sh + 4) != symtab) continue;
        const quint32 link = u32(sh + 24);
        if (link >= count || u32(section(link) + 4) != strtab || u32(sh + 36) != symbolSize) return {};
        const auto symbols = contents(sh), strings = contents(section(link));
        if (symbols.isEmpty() || symbols.size() % symbolSize || strings.isEmpty() || strings.back()) return {};

        QList<Symbol> result;
        for (qsizetype pos = 0; pos < symbols.size(); pos += symbolSize) {
            const char *sym = symbols.data() + pos;
            const quint32 name = u32(sym), address = u32(sym + 4), size = u32(sym + 8);
            const quint8 type = sym[12] & 15;
            const quint16 index = u16(sym + 14);
            if (!index || !name || address >= addressSpace ||
                (type != noType && type != object && type != function)) continue;
            if (index >= firstReserved && index != absolute) continue;
            if (name >= strings.size()) return {};
            quint32 functionSize = 0;
            if (index != absolute) {
                if (index >= count) return {};
                const char *owner = section(index);
                const quint32 flags = u32(owner + 8);
                if (!(flags & alloc)) continue;
                if (type == function && (flags & executable) && size <= addressSpace - address &&
                    address >= u32(owner + 12) && address + size - u32(owner + 12) <= u32(owner + 20)) {
                    functionSize = size;
                }
            }
            // The string table ends in NUL, including for the last entry.
            const QString label = QString::fromUtf8(strings.data() + name);
            if (!label.isEmpty() && !label.contains('\n') && !label.contains('\r')) {
                result.append({label, address, functionSize});
            }
        }
        error.clear();
        return result;
    }
    error = QStringLiteral("ELF has no symbol table");
    return {};
}

// ld can wrap a long input section name onto the preceding line. Only use
// a .text.NAME extent when the matching label starts at its first byte.
static QList<Symbol> readGnuMap(QTextStream &in) {
    const QRegularExpression row(QStringLiteral(
        R"(^\s+(?:\.text\.(\S+)\s+)?0x([0-9a-fA-F]+)\s+(?:0x([0-9a-fA-F]+)\s+.*|([A-Za-z_.$][\w.$]*))\s*$)"));
    QList<Symbol> result;
    QString line, wrapped, name;
    quint32 start = 0, size = 0;
    while (in.readLineInto(&line)) {
        const auto match = row.match(line);
        if (!match.hasMatch()) {
            wrapped = line.startsWith(QStringLiteral(" .text.")) ? line.mid(7).trimmed() : QString();
            continue;
        }
        bool ok;
        const quint32 address = match.captured(2).toUInt(&ok, 16);
        if (!ok || address >= addressSpace) continue;
        if (match.capturedLength(3)) {
            name = match.capturedLength(1) ? match.captured(1) : wrapped;
            start = address;
            size = match.captured(3).toUInt(nullptr, 16);
        } else {
            const QString label = match.captured(4);
            result.append({label, address, label == name && start == address && size <= addressSpace - start ? size : 0});
        }
        wrapped.clear();
    }
    return result;
}

static QList<Symbol> readText(QTextStream &in) {
    QList<Symbol> result;
    QString line;
    if (!in.readLineInto(&line)) return {};
    if (line.startsWith(QStringLiteral("Segment")) || line.startsWith(QStringLiteral("Section"))) {
        while (in.readLineInto(&line) && !line.startsWith(QStringLiteral("Label"))) {}
        in.readLineInto(&line);
        while (in.readLineInto(&line) && !line.isEmpty()) {
            const auto eq = line.indexOf('=');
            if (eq <= 0) continue;
            bool ok;
            const auto address = line.mid(eq + 1).trimmed().toUInt(&ok, 16);
            const auto name = line.left(eq).simplified();
            if (ok && !name.isEmpty()) result.append({name, address});
        }
        return result;
    }
    QRegularExpression equatesRegexp(QStringLiteral("^\\h*\\??\\h*([.A-Z_a-z][.\\w]*)\\h*(?::?=|\\h\\.?equ(?!\\d))\\h*([%@$]\\S+|\\d\\S*[boh]?)\\h*(?:;.*)?$"),
                                     QRegularExpression::CaseInsensitiveOption);
    QRegularExpression typedEquatesRegexp(QStringLiteral("^(.*)_([0-9A-F]{6})\t(.*)$"));
    do {
        if (line.trimmed() == QStringLiteral("Linker script and memory map")) return readGnuMap(in);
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
            result.append({matches.captured(1), addrStr.toUInt(nullptr, base)});
            continue;
        }
        matches = typedEquatesRegexp.match(line);
        if (matches.hasMatch()) {
            result.append({matches.captured(3), matches.captured(2).toUInt(nullptr, 16)});
            continue;
        }
    } while (in.readLineInto(&line));
    return result;
}

ProgramFiles companions(const QString &program) {
    const QFileInfo file(program);
    const auto base = file.completeBaseName();
    ProgramFiles files;
    const auto entries = file.dir().entryInfoList(QDir::Files | QDir::Readable, QDir::Name);
    for (const QFileInfo &entry : entries) {
        if (entry.completeBaseName().compare(base, Qt::CaseInsensitive) != 0) continue;
        const auto suffix = entry.suffix().toLower();
        if (suffix == QStringLiteral("obj")) files.obj = entry.absoluteFilePath();
        if (suffix == QStringLiteral("map")) files.map = entry.absoluteFilePath();
        if (suffix == QStringLiteral("inc")) files.inc = entry.absoluteFilePath();
        if (suffix == QStringLiteral("lab")) files.lab = entry.absoluteFilePath();
    }
    return files;
}

QList<Symbol> readFile(const QString &path, QString &error) {
    error.clear();
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return {};
    }
    if (file.peek(4) == "\x7f" "ELF" || QFileInfo(path).suffix().compare(QStringLiteral("obj"), Qt::CaseInsensitive) == 0) {
        return readElf(file.readAll(), error);
    }
    QTextStream in(&file);
    return readText(in);
}

} // namespace DebugSymbols
