cmake_minimum_required(VERSION 3.13.0)

project(Mesh CXX C)


SET(CMAKE_BUILD_TYPE "" CACHE STRING "Just making sure the default CMAKE_BUILD_TYPE configurations won't interfere" FORCE)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

#Set output folders
# per build directory (several build trees no longer overwrite one another)
set(CMAKE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_OUTPUT_DIRECTORY}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_OUTPUT_DIRECTORY}/lib)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_OUTPUT_DIRECTORY}/lib)
set(CMAKE_HEADER_OUTPUT_DIRECTORY  ${CMAKE_OUTPUT_DIRECTORY}/include)


include(ExternalProject)

ExternalProject_Add(googletest
        GIT_REPOSITORY    https://github.com/google/googletest.git
        GIT_TAG           3e0e32ba300ce8afe695ad3ba7e81b21b7cf237a
        SOURCE_DIR        "${CMAKE_CURRENT_BINARY_DIR}/googletest-src"
        BINARY_DIR        "${CMAKE_CURRENT_BINARY_DIR}/googletest-build"
        INSTALL_COMMAND   ""
        TEST_COMMAND      ""
)

ExternalProject_Add(heap_layers
        GIT_REPOSITORY    https://github.com/emeryberger/Heap-Layers.git
        GIT_TAG           b0b2c2c7c5553b79c534f55317a5ab3e7d011379
        SOURCE_DIR        "${CMAKE_CURRENT_BINARY_DIR}/heap_layers-src"
        BINARY_DIR        "${CMAKE_CURRENT_BINARY_DIR}/heap_layers-build"
        CONFIGURE_COMMAND ""
        BUILD_COMMAND     ""
        INSTALL_COMMAND   ""
        TEST_COMMAND      ""
)

#Create configure options
option(GCOV "Build with gcov profiling support" OFF)
option(CLANGCOV "Build with clangcov profiling support" OFF)
set(RANDOMIZATION "1" CACHE STRING "0: no randomization. 1: freelist init only.  2: freelist init + free fastpath")
set_property(CACHE RANDOMIZATION PROPERTY STRINGS "0;1;2")
option(DISABLE_MESHING "Disable meshing" OFF)
option(SUFFIX "Always suffix the mesh library with randomization + meshing info" OFF)
option(CLANG "Build with clang" OFF)




#Parse options
set(CXX_FLAGS )
set(ENV{CXX_FLAGS} )

if (${CLANG})
    set(CMAKE_CXX_COMPILER clang++)
    set(CMAKE_C_COMPILER clang)
endif()

#Identify compiler and set specific flag
if ("${CMAKE_CXX_COMPILER_ID}" MATCHES "GNU")
    set(GCC TRUE)
    set(CLANGC FALSE)
    set(MSVC FALSE)
    set(ICC FALSE)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" MATCHES "Clang")
    set(GCC FALSE)
    set(CLANGC TRUE)
    set(MSVC FALSE)
    set(ICC FALSE)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" MATCHES "MSVC")
    set(GCC FALSE)
    set(CLANGC FALSE)
    set(MSVC TRUE)
    set(ICC FALSE)
    set(CMAKE_WINDOWS_EXPORT_ALL_SYMBOLS TRUE)
    set(BUILD_SHARED_LIBS TRUE)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" MATCHES "Intel")
    set(GCC FALSE)
    set(CLANGC FALSE)
    set(MSVC FALSE)
    set(ICC TRUE)
endif()

if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

if (CMAKE_BUILD_TYPE STREQUAL "Release")
    include(CheckIPOSupported)
    check_ipo_supported(RESULT HAS_IPO)
    if(${HAS_IPO})
        set(CMAKE_INTERPROCEDURAL_OPTIMIZATION TRUE)
    endif()
endif()

if (${GCOV} AND GCC)
    find_program(GCOVp gcov)
    if (GCOVp)
        add_definitions(--coverage)
        link_libraries(-lgcov)
    endif()
    find_program(LCOVp lcov)
    if (NOT LCOVp)
        message(WARNING "LCOV is not installed.")
    endif()
endif()

if (${CLANGCOV} AND CLANGC)
    add_definitions(--coverage)#ftest-coverage)
    link_libraries(--coverage)
    #todo:
    #add_definitions(-fprofile-instr-generate -fcoverage-mapping)
    #c.prefer('cc', 'clang')
    #c.prefer('cxx', 'clang++')
    #c.prefer('ar', 'llvm-ar')
    #c.prefer('ranlib', 'llvm-ranlib')
    #c.append('ldflags', '-fuse-ld=lld')
endif()



if (NOT ${DISABLE_MESHING})
    add_definitions(-DMESHING_ENABLED=1)
else()
    add_definitions(-DMESHING_ENABLED=0)
endif()

if (${RANDOMIZATION} EQUAL 0)
    add_definitions(-DSHUFFLE_ON_INIT=0)
    add_definitions(-DSHUFFLE_ON_FREE=0)
elseif(${RANDOMIZATION} EQUAL 1)
    add_definitions(-DSHUFFLE_ON_INIT=1)
    add_definitions(-DSHUFFLE_ON_FREE=0)
elseif(${RANDOMIZATION} EQUAL 2)
    add_definitions(-DSHUFFLE_ON_INIT=1)
    add_definitions(-DSHUFFLE_ON_FREE=1)
else()
    message(FATAL_ERROR "Unknown option for Randomization parameter")
endif()

if (NOT MSVC)
    add_compile_options(
            -fPIC
            -pipe
            -fno-builtin-malloc
            -fno-builtin-free
            -fno-omit-frame-pointer
            -ffunction-sections
            -fdata-sections
            -Wall -Wextra -pedantic
            -Werror=pointer-arith
            -Werror=return-type
            -Wtype-limits
            -Wempty-body
            -Winvalid-offsetof
            -Wvariadic-macros
            -Wcast-align
            -Wno-unused-parameter
            -Wno-unused-variable
            -Woverloaded-virtual
            -fvisibility=hidden
    )
endif()

if (NOT WIN32)
    add_compile_options(-pthread)
endif()

if (NOT APPLE AND NOT WIN32)
    add_compile_definitions(
            _DEFAULT_SOURCE
            _BSD_SOURCE
            _XOPEN_SOURCE=700
    )
    add_compile_options(
            -U_FORTIFY_SOURCE
            -Wa,--noexecstack
    )
endif()

if (NOT MSVC)
    add_link_options(-fvisibility=hidden)
endif()

if (CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT MSVC)
    add_compile_options(-march=westmere -mavx2)
    add_link_options(-march=westmere -mavx2)
endif()

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} ${custom_c_flags}")
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${custom_cxx_flags}")

if (NOT APPLE AND NOT WIN32)
    add_link_options(
            -Wl,--no-as-needed
            -Wl,--no-add-needed
            -Wl,--sort-common
            -Wl,--gc-sections
            -Wl,--hash-style=both
            -Wl,--no-undefined
            -Wl,-Bsymbolic-functions
            -Wl,-z,now,-z,relro
            -ftls-model=initial-exec
            -Wl,--exclude-libs,ALL
            -static-libstdc++ -static-libgcc
            -Wl,-Bstatic -l:libstdc++.a -Wl,-Bdynamic
            -lrt
        )
endif()

add_compile_definitions($<$<CONFIG:Release>:_FORTIFY_SOURCE=2>)

#Create folder for coverage
file(MAKE_DIRECTORY ${PROJECT_SOURCE_DIR}/coverage)

#Go to subdirectory to build libraries
add_subdirectory(src)

# Installation: `cmake --install <build dir> [--prefix <dir>]` installs the
# library to <prefix>/lib and the header to <prefix>/include/mesh/mesh.h
# (default prefix /usr/local).  `cmake --build <build dir> --target uninstall`
# removes what was installed.
include(GNUInstallDirs)
if(APPLE)
    # absolute install name, so programs linked with -lmesh find the dylib
    set_target_properties(mesh PROPERTIES INSTALL_NAME_DIR "${CMAKE_INSTALL_FULL_LIBDIR}")
endif()
install(TARGETS mesh
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
        RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES ${PROJECT_SOURCE_DIR}/src/mesh/mesh.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/mesh)

if(NOT TARGET uninstall)
    configure_file(${PROJECT_SOURCE_DIR}/support/cmake_uninstall.cmake.in
                   ${CMAKE_BINARY_DIR}/cmake_uninstall.cmake @ONLY)
    add_custom_target(uninstall COMMAND ${CMAKE_COMMAND} -P ${CMAKE_BINARY_DIR}/cmake_uninstall.cmake)
endif()
