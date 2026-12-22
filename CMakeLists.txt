cmake_minimum_required(VERSION 3.6)

project(hdlcpp VERSION 1.0.0 LANGUAGES CXX)
add_library(${PROJECT_NAME} INTERFACE)

include(GNUInstallDirs)

option(HDLCPP_PYTHON "Build the Python binding with the tests" ON)
option(HDLCPP_FUZZ "Build the libFuzzer target (needs clang)" OFF)
set(HDLCPP_SANITIZERS "" CACHE STRING "Sanitizers for the tests, e.g. address,undefined or thread")

target_include_directories(${PROJECT_NAME}
    INTERFACE ${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_INCLUDEDIR})

install(TARGETS ${PROJECT_NAME} EXPORT ${PROJECT_NAME})

install(DIRECTORY include/hdlcpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

install(EXPORT ${PROJECT_NAME}
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/${PROJECT_NAME}
    NAMESPACE hdlcpp:: FILE ${PROJECT_NAME}-config.cmake
    EXPORT_LINK_INTERFACE_LIBRARIES
)

if (BUILD_HDLCPP_MAIN)
    include_directories(include)
    add_library(${PROJECT_NAME}-main src/main.cpp)
    target_include_directories(${PROJECT_NAME}-main PUBLIC include)
endif()

if (BUILD_TESTING)
    enable_testing()
    if (HDLCPP_SANITIZERS)
        add_compile_options(-fsanitize=${HDLCPP_SANITIZERS} -fno-sanitize-recover=all -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${HDLCPP_SANITIZERS})
    endif()
    include(cmake/Externals.cmake)
    include_directories(include)
    if (BUILD_EXTERNAL)
        add_subdirectory(src)
    endif()
    add_subdirectory(test)
    if (HDLCPP_PYTHON)
        add_subdirectory(python)
    endif()
endif()

if (HDLCPP_FUZZ)
    add_subdirectory(fuzz)
endif()
