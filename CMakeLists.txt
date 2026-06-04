cmake_minimum_required(VERSION 3.16)
project(fe_lite LANGUAGES CXX)

# 使用 C++17，满足 variant、string_view 相关依赖。
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# 开启 CTest；protobuf demo 会注册成端到端测试。
enable_testing()

option(FE_LITE_WITH_PROTOBUF "Build protobuf reflection adapter and proto demo" ON)

# 三方库只使用项目内 install 目录，不依赖系统旧版 protoc/protobuf。
set(FE_LITE_THIRDPARTY_DIR "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty")
set(FE_LITE_PROTOBUF_DIR "${FE_LITE_THIRDPARTY_DIR}/protobuf/install")
set(FE_LITE_ABSEIL_DIR "${FE_LITE_THIRDPARTY_DIR}/abseil/install")
set(FE_LITE_TINYXML2_DIR "${FE_LITE_THIRDPARTY_DIR}/tinyxml2/install")

# 让 find_package 优先从 thirdparty 查找 CMake package。
list(PREPEND CMAKE_PREFIX_PATH
    "${FE_LITE_PROTOBUF_DIR}"
    "${FE_LITE_ABSEIL_DIR}"
    "${FE_LITE_TINYXML2_DIR}"
)

# XML 配置解析依赖 tinyxml2。
find_package(tinyxml2 CONFIG REQUIRED)
# 核心框架使用 Abseil 的 Status 和字符串工具；容器仍使用 std::unordered_map 保持指针/引用语义更可控。
find_package(absl CONFIG REQUIRED)

# fe_lite 是核心抽取框架，后续线上可把它作为动态库/so 接入。
add_library(fe_lite SHARED
    src/fe_lite.cpp
    src/operators.cpp
)

target_include_directories(fe_lite
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(fe_lite PUBLIC
    tinyxml2::tinyxml2
    absl::status
    absl::strings
    ${CMAKE_DL_LIBS}
)

# 本机 CommandLineTools 的 sysroot 下有 libc++ 头文件时显式加入，避免本地 SDK 路径异常。
if(APPLE AND EXISTS "${CMAKE_OSX_SYSROOT}/usr/include/c++/v1")
    target_include_directories(fe_lite SYSTEM PUBLIC
        "${CMAKE_OSX_SYSROOT}/usr/include/c++/v1"
    )
endif()

if(FE_LITE_WITH_PROTOBUF)
    # protobuf 34 的 C++ runtime 依赖 abseil；两者都从 thirdparty/install 加载。
    find_package(Protobuf CONFIG REQUIRED)

    # 使用项目内 protoc 生成 proto3 C++ 代码，避免误用本机旧 protoc 2.x。
    set(FE_LITE_PROTOC "${FE_LITE_PROTOBUF_DIR}/bin/protoc")
    set(FE_LITE_PROTO_FILE "${CMAKE_CURRENT_SOURCE_DIR}/proto/fe_lite.proto")
    set(FE_LITE_GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/generated")
    set(FE_LITE_GENERATED_PROTO_CC "${FE_LITE_GENERATED_DIR}/fe_lite.pb.cc")
    set(FE_LITE_GENERATED_PROTO_H "${FE_LITE_GENERATED_DIR}/fe_lite.pb.h")
    file(MAKE_DIRECTORY "${FE_LITE_GENERATED_DIR}")
    add_custom_command(
        OUTPUT "${FE_LITE_GENERATED_PROTO_CC}" "${FE_LITE_GENERATED_PROTO_H}"
        COMMAND "${FE_LITE_PROTOC}" -I "${CMAKE_CURRENT_SOURCE_DIR}/proto"
                --cpp_out="${FE_LITE_GENERATED_DIR}" "${FE_LITE_PROTO_FILE}"
        DEPENDS "${FE_LITE_PROTO_FILE}" "${FE_LITE_PROTOC}"
        COMMENT "Generating protobuf C++ sources with thirdparty protoc"
        VERBATIM
    )

    # protobuf_adapter 通过 protobuf Reflection 把 PB message 映射到 FeatureValue。
    target_sources(fe_lite PRIVATE src/protobuf_adapter.cpp)
    target_link_libraries(fe_lite PUBLIC protobuf::libprotobuf)
endif()

if(APPLE)
    # macOS 下把 thirdparty 动态库路径写入 rpath，运行 demo/test 时不用额外设置 DYLD_LIBRARY_PATH。
    set(FE_LITE_RPATHS
        "${FE_LITE_PROTOBUF_DIR}/lib"
        "${FE_LITE_ABSEIL_DIR}/lib"
        "${FE_LITE_TINYXML2_DIR}/lib"
    )
    set_target_properties(fe_lite PROPERTIES
        BUILD_RPATH "${FE_LITE_RPATHS}"
        INSTALL_RPATH "${FE_LITE_RPATHS}"
    )
endif()

if(FE_LITE_WITH_PROTOBUF)
    # protobuf 端到端 demo：构造 FeRequest PB -> 反射转换 -> 按广告展开样本 -> 抽取特征。
    add_executable(fe_lite_proto_demo
        examples/proto_demo.cpp
        "${FE_LITE_GENERATED_PROTO_CC}"
    )
    target_include_directories(fe_lite_proto_demo PRIVATE "${FE_LITE_GENERATED_DIR}")
    target_link_libraries(fe_lite_proto_demo PRIVATE fe_lite)
    if(APPLE)
        set_target_properties(fe_lite_proto_demo PROPERTIES
            BUILD_RPATH "${FE_LITE_RPATHS}"
            INSTALL_RPATH "${FE_LITE_RPATHS}"
        )
    endif()

    # CTest 测试名为 fe_lite_proto_e2e，实际执行 build/fe_lite_proto_demo。
    add_test(NAME fe_lite_proto_e2e COMMAND fe_lite_proto_demo)

    add_executable(fe_lite_offline_runner
        examples/offline_runner.cpp
        "${FE_LITE_GENERATED_PROTO_CC}"
    )
    target_include_directories(fe_lite_offline_runner PRIVATE "${FE_LITE_GENERATED_DIR}")
    target_link_libraries(fe_lite_offline_runner PRIVATE fe_lite)
    if(APPLE)
        set_target_properties(fe_lite_offline_runner PROPERTIES
            BUILD_RPATH "${FE_LITE_RPATHS}"
            INSTALL_RPATH "${FE_LITE_RPATHS}"
        )
    endif()
endif()
