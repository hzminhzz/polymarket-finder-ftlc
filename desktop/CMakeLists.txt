cmake_minimum_required(VERSION 3.25)
project(PolymarketFinder VERSION 11.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets)

set(CHADCN_ROOT "/home/quant/dev/chadcn" CACHE PATH "Path to jasonkneen/chadcn checkout")
set(CHADCN_BUILD "${CHADCN_ROOT}/build" CACHE PATH "Path to built chadcn directory")

if(EXISTS "${CHADCN_BUILD}/libshadcn_canvas.a" OR EXISTS "${CHADCN_BUILD}/shadcn_canvas.lib")
    message(STATUS "Using prebuilt chadcn (canvas + base + core) from ${CHADCN_BUILD}")
    foreach(comp canvas base core)
        add_library(chadcn_${comp} STATIC IMPORTED)
        if(WIN32)
            set_target_properties(chadcn_${comp} PROPERTIES
                IMPORTED_LOCATION "${CHADCN_BUILD}/shadcn_${comp}.lib"
                INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
            )
        else()
            set_target_properties(chadcn_${comp} PROPERTIES
                IMPORTED_LOCATION "${CHADCN_BUILD}/libshadcn_${comp}.a"
                INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
            )
        endif()
    endforeach()
    set(CHADCN_LIBS chadcn_canvas chadcn_base chadcn_core)
else()
    find_package(shadcn CONFIG REQUIRED COMPONENTS canvas base core)
    set(CHADCN_LIBS shadcn::canvas shadcn::base shadcn::core)
endif()

if(WIN32)
    qt_add_executable(PolymarketFinder WIN32 main.cpp)
else()
    qt_add_executable(PolymarketFinder main.cpp)
endif()

if(MSVC)
    # CRITICAL: Force UTF-8 source & execution charset on MSVC so Vietnamese literals never garble!
    target_compile_options(PolymarketFinder PRIVATE /utf-8 $<$<CONFIG:Release>:/O2 /Oi /Ot>)
endif()

qt_add_resources(PolymarketFinder "app_fonts"
    PREFIX "/"
    FILES
        fonts/BeVietnamPro-Regular.ttf
        fonts/BeVietnamPro-Medium.ttf
        fonts/BeVietnamPro-SemiBold.ttf
        fonts/BeVietnamPro-Bold.ttf
        fonts/OpenMono-SemiCondensed.ttf
        fonts/OpenMono-SemiCondensedSemiBold.ttf
)

target_link_libraries(PolymarketFinder PRIVATE Qt6::Widgets ${CHADCN_LIBS})

option(BUILD_PORTABLE_ENGINE "Build native C++23 pm_wallet_ftlc engine alongside desktop app" OFF)
if(BUILD_PORTABLE_ENGINE)
    find_package(CURL REQUIRED)
    find_package(ZLIB REQUIRED)
    find_package(unofficial-sqlite3 CONFIG REQUIRED)
    find_package(libdeflate CONFIG QUIET)
    find_package(mimalloc CONFIG QUIET)
    add_executable(pm_wallet_ftlc ../src/pm_wallet_ftlc.cpp)
    target_compile_definitions(pm_wallet_ftlc PRIVATE PM_PORTABLE_CXX=1 NOMINMAX WIN32_LEAN_AND_MEAN)
    if(libdeflate_FOUND)
        message(STATUS "Enabling SIMD libdeflate (3.5-4.5x faster RFC1950 zlib inflate/deflate)")
        target_compile_definitions(pm_wallet_ftlc PRIVATE PM_USE_LIBDEFLATE=1)
        if(TARGET libdeflate::libdeflate_shared)
            target_link_libraries(pm_wallet_ftlc PRIVATE libdeflate::libdeflate_shared)
        elseif(TARGET libdeflate::libdeflate_static)
            target_link_libraries(pm_wallet_ftlc PRIVATE libdeflate::libdeflate_static)
        endif()
    endif()
    if(MSVC)
        # Native Windows MSVC peak-throughput flags: intrinsics, favor speed, WPO/LTCG, COMDAT folding
        target_compile_options(pm_wallet_ftlc PRIVATE /utf-8 /O2 /Oi /Ot /Oy /GL /Gw /Gy /DNDEBUG)
        target_link_options(pm_wallet_ftlc PRIVATE /LTCG /OPT:REF /OPT:ICF)
        target_link_libraries(pm_wallet_ftlc PRIVATE CURL::libcurl unofficial::sqlite3::sqlite3 ZLIB::ZLIB winhttp)
        if(mimalloc_FOUND)
            message(STATUS "Enabling Microsoft mimalloc lock-free Windows allocator")
            target_compile_definitions(pm_wallet_ftlc PRIVATE PM_USE_MIMALLOC=1)
            if(TARGET mimalloc)
                target_link_libraries(pm_wallet_ftlc PRIVATE mimalloc)
            elseif(TARGET mimalloc-static)
                target_link_libraries(pm_wallet_ftlc PRIVATE mimalloc-static)
            endif()
        endif()
    else()
        target_link_libraries(pm_wallet_ftlc PRIVATE CURL::libcurl unofficial::sqlite3::sqlite3 ZLIB::ZLIB pthread)
    endif()
endif()
