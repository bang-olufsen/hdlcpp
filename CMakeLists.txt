cmake_minimum_required(VERSION 3.6)

project(hdlcpp VERSION 1.0.0 LANGUAGES CXX)
add_library(${PROJECT_NAME} INTERFACE)

include(GNUInstallDirs)

target_include_directories(${PROJECT_NAME}
    INTERFACE ${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_INCLUDEDIR})

install(TARGETS ${PROJECT_NAME} EXPORT ${PROJECT_NAME})

install(FILES include/Hdlcpp.hpp include/HdlcppBlocking.hpp include/HdlcppDecoder.hpp include/HdlcppEncode.hpp
    include/HdlcppFrame.hpp include/HdlcppLink.hpp include/HdlcppPlatform.hpp include/HdlcppStd.hpp include/HdlcppZephyr.hpp
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/hdlcpp)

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
    include(cmake/Externals.cmake)
    include_directories(include)
    if (BUILD_EXTERNAL)
        add_subdirectory(src)
    endif()
    add_subdirectory(test)
    add_subdirectory(python)
endif()
