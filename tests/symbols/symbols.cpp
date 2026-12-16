#include "../../gui/qt/debugger/symbols.h"

#include <QFile>
#include <QTemporaryDir>
#include <QtEndian>
#include <cstdio>
#include <cstdlib>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "line %d: %s\n", __LINE__, #condition); std::abort(); \
} } while (0)

// Minimal linked CE ELF with one function, a NOTYPE global and an undefined symbol.
static QByteArray program() {
    QByteArray data(52 + 4 * 40 + 4 * 16, '\0');
    data.replace(0, 7, "\x7f" "ELF\x01\x01\x01");
    auto word = [&](int pos, quint16 value) { qToLittleEndian(value, data.data() + pos); };
    auto dword = [&](int pos, quint32 value) { qToLittleEndian(value, data.data() + pos); };
    word(16, 2);
    word(18, 220);
    dword(20, 1);
    dword(32, 52);
    dword(36, 0x84);
    word(40, 52);
    word(46, 40);
    word(48, 4);
    constexpr int text = 92, sym = 132, str = 172, first = 228;
    dword(text + 4, 1);
    dword(text + 8, 6);
    dword(text + 12, 0xd10000);
    dword(text + 20, 0x100);
    dword(sym + 4, 2);
    dword(sym + 16, 212);
    dword(sym + 20, 64);
    dword(sym + 24, 3);
    dword(sym + 36, 16);
    dword(str + 4, 3);
    dword(str + 16, data.size());
    const QByteArray names("\0_main\0_value\0_unused\0", 22);
    dword(str + 20, names.size());
    data += names;
    dword(first, 1);
    dword(first + 4, 0xd10000);
    dword(first + 8, 32);
    data[first + 12] = 0x12;
    word(first + 14, 1);
    dword(first + 16, 7);
    dword(first + 20, 0xd10020);
    word(first + 30, 1);
    dword(first + 32, 14);
    return data;
}

int main() {
    QTemporaryDir dir;
    CHECK(dir.isValid());
    QString error;
    auto read = [&](const QByteArray &contents, const QString &name = "test.map") {
        QFile file(dir.filePath(name));
        CHECK(file.open(QIODevice::WriteOnly));
        CHECK(file.write(contents) == contents.size());
        file.close();
        return DebugSymbols::readFile(file.fileName(), error);
    };
    const auto elf = program();
    auto symbols = read(elf, "test.obj");
    CHECK(error.isEmpty() && symbols.size() == 2);
    CHECK(symbols[0].name == "_main" && symbols[0].address == 0xd10000 && symbols[0].functionSize == 32);
    CHECK(symbols[1].name == "_value" && symbols[1].address == 0xd10020 && !symbols[1].functionSize);
    auto special = elf;
    for (const auto index : {0xff00, 0xfff2, 0xffff}) {
        qToLittleEndian<quint16>(index, special.data() + 228 + 30);
        const auto filtered = read(special);
        CHECK(error.isEmpty() && filtered.size() == 1 && filtered[0].name == "_main");
    }
    qToLittleEndian<quint16>(0xfff1, special.data() + 228 + 30);
    const auto absolute = read(special);
    CHECK(error.isEmpty() && absolute.size() == 2 && absolute[1].address == 0xd10020);
    DebugSymbols::Functions functions;
    functions.insert(symbols[0].address, symbols[0]);
    CHECK(!DebugSymbols::functionAt(functions, 0xd0ffff));
    const auto *main = DebugSymbols::functionAt(functions, 0xd10000);
    CHECK(main && main->location(0xd10000) == "_main");
    CHECK(DebugSymbols::functionAt(functions, 0xd1001f) == main);
    CHECK(main->location(0xd1001f) == "_main+$1F");
    CHECK(!DebugSymbols::functionAt(functions, 0xd10020));
    auto oversized = elf;
    qToLittleEndian<quint32>(0xffffffff, oversized.data() + 228 + 8);
    symbols = read(oversized);
    CHECK(symbols.size() == 2 && !symbols[0].functionSize);
    for (const int offset : {5, 16, 18, 35, 46, 48, 132+24, 132+36, 172+19, 228+16, 228+30}) {
        auto bad = elf;
        bad[offset] = char(0xff);
        CHECK(read(bad, "bad.obj").isEmpty() && !error.isEmpty());
    }
    CHECK(read(elf.chopped(1)).isEmpty() && !error.isEmpty());
    CHECK(read("_bad = $F00000", "bad.obj").isEmpty() && !error.isEmpty());

    symbols = read("Discarded input sections\n  0x1234 _discarded\n\nLinker script and memory map\n"
                   " 0x00d10000 LOAD_ADDR = 0xd10000\n .text._main 0x00d10000 0x20 obj/main.o\n"
                   "  0x00d10000  _main\n .text._long_function\n  0x00d10020 0x13 obj/main.o\n"
                   "  0x00d10020 _long_function\n  0x00d05000 _value\n  0x01000000 _overflow\n");
    CHECK(error.isEmpty() && symbols.size() == 3);
    CHECK(symbols[0].name == "_main" && symbols[0].functionSize == 32);
    CHECK(symbols[1].name == "_long_function" && symbols[1].functionSize == 19);
    CHECK(symbols[2].name == "_value" && symbols[2].address == 0xd05000 && !symbols[2].functionSize);

    symbols = read("Section 1\nLabel\n-----\ninvalid\nstart = D10000\n\n");
    CHECK(symbols.size() == 1 && symbols[0].address == 0xd10000);
    symbols = read("one .equ 1234h\ntwo := $abcd ; comment\naddr_D01234\tthree\n", "test.inc");
    CHECK(symbols.size() == 3 && symbols[0].address == 0x1234 && symbols[1].address == 0xabcd);
    CHECK(symbols[2].name == "three" && symbols[2].address == 0xd01234);

    read("other = $1234", "other.lab");
    read("label = $1234", "TEST.LAB");
    auto files = DebugSymbols::companions(dir.filePath("test.8xp"));
    CHECK(files.obj == dir.filePath("test.obj") && files.map == dir.filePath("test.map"));
    CHECK(files.lab == dir.filePath("TEST.LAB") && files.inc == dir.filePath("test.inc"));
    files = DebugSymbols::companions(dir.filePath("test.v2.8xp"));
    CHECK(files.obj.isEmpty() && files.lab.isEmpty() && files.inc.isEmpty() && files.map.isEmpty());
}
