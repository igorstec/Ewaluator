#cmake solution
add_executable(evaluator main.cpp)

target_link_libraries(evaluator err)

# 1. Obsługa wątków (pthread)
# 'Threads' to wbudowany pakiet CMake. Znajduje bibliotekę niezależnie od systemu.
# Na Linuxie doda -lpthread, na innych systemach zrobi to, co konieczne.
find_package(Threads REQUIRED)
target_link_libraries(evaluator Threads::Threads)

# 2. Obsługa biblioteki RT (Realtime)
# Dodajemy bibliotekę 'rt' TYLKO jeśli jesteśmy na Linuxie, a nie na Apple.
if(UNIX AND NOT APPLE)
    target_link_libraries(evaluator rt)
endif()

add_compile_definitions(ORDERED_OUTPUT=1)
