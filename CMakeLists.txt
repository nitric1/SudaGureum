cmake_minimum_required(VERSION 3.16)

if(POLICY CMP0141)
    cmake_policy(SET CMP0141 NEW)
endif()

if(CMAKE_GENERATOR MATCHES "^Visual Studio" AND NOT DEFINED CMAKE_CONFIGURATION_TYPES
        AND NOT DEFINED ENV{CMAKE_CONFIGURATION_TYPES})
    set(CMAKE_CONFIGURATION_TYPES "Debug;Release" CACHE STRING "Available build configurations")
endif()

project(SudaGureum LANGUAGES C CXX)

set(LIBRARY_OUTPUT_PATH ${PROJECT_BINARY_DIR}/Bin)
set(EXECUTABLE_OUTPUT_PATH ${PROJECT_BINARY_DIR}/Bin)

file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS "SudaGureum/*.cpp")
add_executable(SudaGureum ${SOURCES})
set_target_properties(SudaGureum PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON)

# The MSVC build gets its Boost component packages from the vcpkg manifest.
if(MSVC)
    set(boost_package_mode CONFIG)
endif()
find_package(Boost 1.51.0 ${boost_package_mode} REQUIRED COMPONENTS
    algorithm endian locale multi_index program_options serialization signals2 uuid)
find_package(OpenSSL REQUIRED)
find_package(ZLIB REQUIRED)

set(submodules "${CMAKE_CURRENT_SOURCE_DIR}/External/SubmoduleLib")
set(sqlitecpp "${submodules}/SQLiteCpp")
file(GLOB sqlitecpp_sources CONFIGURE_DEPENDS "${sqlitecpp}/src/*.cpp")
add_library(SQLiteCpp STATIC ${sqlitecpp_sources} "${sqlitecpp}/sqlite3/sqlite3.c")
target_compile_features(SQLiteCpp PRIVATE cxx_std_11)
target_include_directories(SQLiteCpp PUBLIC "${sqlitecpp}/include" PRIVATE "${sqlitecpp}/sqlite3")
target_compile_definitions(SQLiteCpp PRIVATE SQLITECPP_ENABLE_ASSERT_HANDLER)

if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(SQLiteCpp PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
endif()

add_library(http-parser STATIC "${submodules}/http-parser/http_parser.c")

set(scrypt "${submodules}/scrypt")
set(scrypt_wrapper "${CMAKE_CURRENT_SOURCE_DIR}/External/WrapperProject/scryptcrypto")
add_library(scryptcrypto STATIC
    "${scrypt}/lib/crypto/crypto_scrypt.c"
    "${scrypt}/lib/crypto/crypto_scrypt_smix.c"
    "${scrypt}/libcperciva/util/insecure_memzero.c"
    "${scrypt}/libcperciva/util/warnp.c")
target_include_directories(scryptcrypto PRIVATE
    "${scrypt}" "${scrypt}/libcperciva/alg" "${scrypt}/libcperciva/cpusupport" "${scrypt}/libcperciva/util")
target_compile_definitions(scryptcrypto PRIVATE HAVE_CONFIG_H)
if(WIN32)
    target_include_directories(scryptcrypto PRIVATE "${scrypt_wrapper}")
else()
    include(CheckSymbolExists)
    check_symbol_exists(mmap "sys/mman.h" HAVE_MMAP)
    check_symbol_exists(posix_memalign "stdlib.h" HAVE_POSIX_MEMALIGN)
    configure_file("${scrypt_wrapper}/config.h.in" "${CMAKE_CURRENT_BINARY_DIR}/scrypt/config.h")
    target_include_directories(scryptcrypto PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/scrypt")
endif()

target_include_directories(SudaGureum PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${submodules}"
    "${submodules}/asio/include"
    "${submodules}/rapidjson/include"
    "${submodules}/spdlog/include")
target_link_libraries(SudaGureum PRIVATE
    Boost::algorithm Boost::endian Boost::locale Boost::multi_index
    Boost::program_options Boost::serialization Boost::signals2 Boost::uuid
    OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB SQLiteCpp http-parser scryptcrypto)

if(MSVC)
    if(NOT CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
        message(FATAL_ERROR "The Windows MSVC build requires the x64 target architecture.")
    endif()

    target_compile_options(http-parser PRIVATE /wd4244)
    target_sources(scryptcrypto PRIVATE
        "${scrypt}/lib/crypto/crypto_scrypt_smix_sse2.c"
        "${scrypt}/libcperciva/cpusupport/cpusupport_x86_aesni.c"
        "${scrypt}/libcperciva/cpusupport/cpusupport_x86_sse2.c"
        "${scrypt}/libcperciva/util/asprintf.c"
        "${scrypt}/libcperciva/util/getopt.c"
        "${scrypt}/libcperciva/util/humansize.c"
        "${scrypt_wrapper}/cpuid.c"
        "${scrypt_wrapper}/sha256.c")
    target_include_directories(scryptcrypto PRIVATE "${scrypt}/lib/util")
    target_compile_definitions(scryptcrypto PRIVATE
        CPUSUPPORT_CONFIG_FILE="cpuconfig.h" _CRT_NONSTDC_NO_DEPRECATE _CRT_SECURE_NO_WARNINGS)

    foreach(target IN ITEMS SudaGureum SQLiteCpp http-parser scryptcrypto)
        target_compile_definitions(${target} PRIVATE UNICODE _UNICODE "$<$<CONFIG:Debug>:_DEBUG>")
        target_compile_options(${target} PRIVATE /W3 /sdl /Zc:inline
            "$<$<CONFIG:Debug>:/Od;/JMC>"
            "$<$<CONFIG:Release>:/Ox;/Ob2;/Oi;/Ot;/Oy;/Gy;/GL>")
        set_target_properties(${target} PROPERTIES
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL")
        if(POLICY CMP0141)
            set_target_properties(${target} PROPERTIES MSVC_DEBUG_INFORMATION_FORMAT
                "$<$<CONFIG:Debug>:EditAndContinue>$<$<CONFIG:Release,RelWithDebInfo>:ProgramDatabase>")
        else()
            target_compile_options(${target} PRIVATE "$<$<CONFIG:Debug>:/ZI>" "$<$<CONFIG:Release>:/Zi>")
        endif()
    endforeach()
    foreach(target IN ITEMS SQLiteCpp http-parser scryptcrypto)
        target_compile_definitions(${target} PRIVATE _LIB)
        set_property(TARGET ${target} PROPERTY STATIC_LIBRARY_OPTIONS "$<$<CONFIG:Release>:/LTCG>")
    endforeach()

    target_include_directories(SudaGureum PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/External/Include64" "${CMAKE_CURRENT_SOURCE_DIR}/External/Include"
        "${sqlitecpp}/sqlite3")
    target_precompile_headers(SudaGureum PRIVATE SudaGureum/Common.h)
    target_compile_definitions(SudaGureum PRIVATE WIN32 _CONSOLE)
    target_compile_options(SudaGureum PRIVATE /EHsc /Zm200 /Bv /utf-8 /bigobj "$<$<CONFIG:Release>:/MP>")
    target_link_options(SudaGureum PRIVATE /SUBSYSTEM:CONSOLE /DEBUG
        "$<$<CONFIG:Debug>:/INCREMENTAL>"
        "$<$<CONFIG:Release>:/INCREMENTAL:NO;/LTCG:incremental;/OPT:REF;/OPT:ICF>")
else()
    target_sources(scryptcrypto PRIVATE "${scrypt}/libcperciva/alg/sha256.c")
    # The generic SMix accesses the same buffer through size_t and uint32_t pointers.
    set_source_files_properties("${scrypt}/lib/crypto/crypto_scrypt_smix.c" PROPERTIES
        COMPILE_OPTIONS -fno-strict-aliasing)
    target_compile_options(SudaGureum PRIVATE -pedantic -W -Wall -pipe -march=native "$<$<CONFIG:Debug>:-g3;-O0>")
endif()

if(WIN32)
    target_link_libraries(SudaGureum PRIVATE icu)
else()
    find_package(ICU REQUIRED COMPONENTS uc)
    target_link_libraries(SudaGureum PRIVATE ICU::uc)
endif()
