cmake_minimum_required(VERSION 3.16)
project(cemu_symbol_tests LANGUAGES CXX)

find_package(Qt6 REQUIRED COMPONENTS Core)
add_executable(symbol-tests symbols.cpp ../../gui/qt/debugger/symbols.cpp)
target_compile_features(symbol-tests PRIVATE cxx_std_20)
target_link_libraries(symbol-tests PRIVATE Qt6::Core)
enable_testing()
add_test(NAME symbol-tests COMMAND symbol-tests)
