cmake_minimum_required(VERSION 3.25)
project(PolymarketFinder VERSION 11.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets)

set(CHADCN_ROOT "/home/quant/dev/chadcn" CACHE PATH "Path to jasonkneen/chadcn checkout")
set(CHADCN_BUILD "${CHADCN_ROOT}/build" CACHE PATH "Path to built chadcn directory")

if(EXISTS "${CHADCN_BUILD}/libshadcn_widgets.a" OR EXISTS "${CHADCN_BUILD}/shadcn_widgets.lib")
    message(STATUS "Using prebuilt chadcn from ${CHADCN_BUILD}")
    add_library(chadcn_widgets STATIC IMPORTED)
    if(WIN32)
        set_target_properties(chadcn_widgets PROPERTIES
            IMPORTED_LOCATION "${CHADCN_BUILD}/shadcn_widgets.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
        )
    else()
        set_target_properties(chadcn_widgets PROPERTIES
            IMPORTED_LOCATION "${CHADCN_BUILD}/libshadcn_widgets.a"
            INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
        )
    endif()
    add_library(chadcn_core STATIC IMPORTED)
    if(WIN32)
        set_target_properties(chadcn_core PROPERTIES
            IMPORTED_LOCATION "${CHADCN_BUILD}/shadcn_core.lib"
            INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
        )
    else()
        set_target_properties(chadcn_core PROPERTIES
            IMPORTED_LOCATION "${CHADCN_BUILD}/libshadcn_core.a"
            INTERFACE_INCLUDE_DIRECTORIES "${CHADCN_ROOT}/include"
        )
    endif()
    set(CHADCN_LIBS chadcn_widgets chadcn_core)
else()
    find_package(shadcn CONFIG REQUIRED COMPONENTS widgets)
    set(CHADCN_LIBS shadcn::widgets)
endif()

if(WIN32)
    qt_add_executable(PolymarketFinder WIN32 main.cpp)
else()
    qt_add_executable(PolymarketFinder main.cpp)
endif()

target_link_libraries(PolymarketFinder PRIVATE Qt6::Widgets ${CHADCN_LIBS})
