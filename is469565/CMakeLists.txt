cmake_minimum_required(VERSION 3.24)

project(evaluator LANGUAGES C CXX)

# set(CMAKE_VERBOSE_MAKEFILE ON)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_compile_options(
    -Werror
    -Wall -Wextra
    -Wno-sign-compare -Wno-unused-parameter -Wno-uninitialized -Wno-unused-function
)

if (CMAKE_BUILD_TYPE STREQUAL "Release")
    add_compile_options(-march=native -O3)
endif()

# 1. Próbujemy znaleźć program. Podajemy 'HINTS', gdzie może być na macOS.
find_program(
        CLANG_TIDY_EXE
        NAMES "clang-tidy"
        HINTS "/opt/homebrew/opt/llvm/bin" "/usr/local/opt/llvm/bin"
        DOC "Path to clang-tidy executable"
)

# 2. Sprawdzamy, czy znaleziono
if(CLANG_TIDY_EXE)
    message(STATUS "Found clang-tidy: ${CLANG_TIDY_EXE}")
    # Ustawiamy zmienną, której używa CMake do uruchamiania lintera
    set(CMAKE_C_CLANG_TIDY "${CLANG_TIDY_EXE}")
else()
    # 3. Jeśli nie znaleziono - ostrzegamy, ale NIE PRZERYWAMY kompilacji.
    # To kluczowe dla "portable" kodu - inni mogą nie mieć lintera, a chcą skompilować program.
    message(WARNING "clang-tidy not found! Static analysis will be disabled.")
endif()

# Optionally: include-what-you-use to minimize #include-s.
# find_program(IWYU_PATH NAMES include-what-you-use iwyu)
# if(IWYU_PATH)
#     set(CMAKE_C_INCLUDE_WHAT_YOU_USE ${IWYU_PATH})
# else()
#     message(WARNING "Could not find the program include-what-you-use / iwyu")
# endif()


# Default sizes (fall back to 4) but allow overrides via environment variables
if(DEFINED ENV{STATE_SIZE})
    set(STATE_SIZE $ENV{STATE_SIZE})
else()
    set(STATE_SIZE 4)
endif()

if(DEFINED ENV{ACTION_SIZE})
    set(ACTION_SIZE $ENV{ACTION_SIZE})
else()
    set(ACTION_SIZE 4)
endif()

if(DEFINED ENV{NAME_SIZE})
    set(NAME_SIZE $ENV{NAME_SIZE})
else()
    set(NAME_SIZE 4)
endif()

add_compile_definitions(STATE_SIZE=${STATE_SIZE})
add_compile_definitions(ACTION_SIZE=${ACTION_SIZE})
add_compile_definitions(NAME_SIZE=${NAME_SIZE})

include_directories(${PROJECT_SOURCE_DIR})

add_subdirectory(common)
add_subdirectory(demo)
add_subdirectory(solution)
