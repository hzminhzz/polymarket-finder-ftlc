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

target_link_libraries(PolymarketFinder PRIVATE Qt6::Widgets ${CHADCN_LIBS})
