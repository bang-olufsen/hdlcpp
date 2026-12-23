set(MODULE_NAME catch)

if(BUILD_TESTING)
    add_library(${MODULE_NAME} src/catch.cpp)
    target_include_directories(${MODULE_NAME} PUBLIC ${PROJECT_SOURCE_DIR}/src/external/Catch2/single_include/catch2)
    # Catch 2.4's signal handler doesn't build on glibc >= 2.34 (SIGSTKSZ is no longer a constant)
    target_compile_definitions(${MODULE_NAME} PUBLIC CATCH_CONFIG_NO_POSIX_SIGNALS)
endif()
