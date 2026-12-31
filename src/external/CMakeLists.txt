if (BUILD_TESTING AND HDLCPP_PYTHON)
    set(-DCMAKE_CXX_STANDARD=20)
    add_subdirectory(pybind11)
endif()
