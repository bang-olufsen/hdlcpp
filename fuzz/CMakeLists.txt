set(MODULE_NAME fuzz-hdlcpp)

add_executable(${MODULE_NAME} FuzzHdlcpp.cpp)
target_include_directories(${MODULE_NAME} PRIVATE ${PROJECT_SOURCE_DIR}/include)
target_compile_features(${MODULE_NAME} PRIVATE cxx_std_20)
target_compile_options(${MODULE_NAME} PRIVATE -Wall -Wextra -Werror -g -O1
    -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
target_link_options(${MODULE_NAME} PRIVATE -fsanitize=fuzzer,address,undefined)
