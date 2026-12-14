# =============================================================================
# emacs-whispr -- 纯 C/C++/ObjC macOS 实时语音转写核心（零 Python）
#
#   C11 + C++17 + Objective-C(ARC)，目标平台 macOS arm64（Apple Silicon）。
#
#   依赖由 scripts/fetch-deps.sh 拉到 third_party/（不入 git）：
#     third_party/miniaudio/miniaudio.h
#     third_party/yyjson/{yyjson.h,yyjson.c}
#     third_party/sherpa-onnx/include/sherpa-onnx/c-api/c-api.h
#     third_party/sherpa-onnx/lib/*.dylib
#
#   常用命令：
#     bash scripts/fetch-deps.sh
#     cmake -B build -G Ninja && cmake --build build
#     cmake -B build -G Ninja -DWHISPR_ENABLE_ASAN=ON      # ASan/UBSan 调试构建
#     bash scripts/install-helper.sh                        # 组装并签名 WhisperCore.app
# =============================================================================
cmake_minimum_required(VERSION 3.20)

project(emacs-whispr
        VERSION 0.1.0
        DESCRIPTION "emacs-whispr native realtime speech-to-text core"
        LANGUAGES C CXX OBJC)

if(NOT APPLE)
    message(FATAL_ERROR "emacs-whispr 核心只支持 macOS（依赖 CoreAudio / AVFoundation / Process Tap）。")
endif()

set(WHISPR_ROOT ${CMAKE_CURRENT_SOURCE_DIR})
set(WHISPR_THIRD_PARTY ${WHISPR_ROOT}/third_party)

# --------------------------------------------------------------- 构建类型/标准
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS Debug Release RelWithDebInfo MinSizeRel)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)          # 需要 pthread / kqueue 等 POSIX 扩展

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_OBJC_STANDARD 17)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

enable_testing()

# --------------------------------------------------------------- 目标架构 arm64
# 默认锁定 arm64（sherpa-onnx 预编译包是 arm64-only，混编 x86_64 会链接失败）
if(NOT CMAKE_OSX_ARCHITECTURES)
    set(CMAKE_OSX_ARCHITECTURES "arm64" CACHE STRING "macOS 架构（本项目只支持 arm64）" FORCE)
endif()

if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
    # Process Tap API 需要 macOS 14.2+；此处取 14.0 作为链接下限，
    # 运行期对 14.2 才有的符号做可用性判断。
    set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "macOS 最低部署版本" FORCE)
    message(STATUS "未指定 CMAKE_OSX_DEPLOYMENT_TARGET，使用 14.0")
endif()

# --------------------------------------------------------------- 项目选项
option(WHISPR_ENABLE_ASAN "开启 AddressSanitizer + UndefinedBehaviorSanitizer" OFF)
option(WHISPR_BUILD_TESTS "构建 core/tests 下的离线单测" ON)
option(WHISPR_WERROR "把编译警告视为错误" OFF)

# --------------------------------------------------------------- 依赖存在性检查
set(WHISPR_MINIAUDIO_HEADER ${WHISPR_THIRD_PARTY}/miniaudio/miniaudio.h)
set(WHISPR_YYJSON_DIR      ${WHISPR_THIRD_PARTY}/yyjson)
set(WHISPR_SHERPA_DIR      ${WHISPR_THIRD_PARTY}/sherpa-onnx)
set(WHISPR_SHERPA_INCLUDE  ${WHISPR_SHERPA_DIR}/include)
set(WHISPR_SHERPA_LIBDIR   ${WHISPR_SHERPA_DIR}/lib)
set(WHISPR_SHERPA_CAPI     ${WHISPR_SHERPA_LIBDIR}/libsherpa-onnx-c-api.dylib)

set(_missing "")
foreach(_f ${WHISPR_MINIAUDIO_HEADER}
          ${WHISPR_YYJSON_DIR}/yyjson.h
          ${WHISPR_YYJSON_DIR}/yyjson.c
          ${WHISPR_SHERPA_INCLUDE}/sherpa-onnx/c-api/c-api.h
          ${WHISPR_SHERPA_CAPI})
    if(NOT EXISTS ${_f})
        list(APPEND _missing ${_f})
    endif()
endforeach()
file(GLOB _onnxrt ${WHISPR_SHERPA_LIBDIR}/libonnxruntime*.dylib)
if(NOT _onnxrt)
    list(APPEND _missing ${WHISPR_SHERPA_LIBDIR}/libonnxruntime*.dylib)
endif()

if(_missing)
    string(REPLACE ";" "\n    " _missing_pretty "${_missing}")
    message(FATAL_ERROR
        "缺少第三方依赖：\n    ${_missing_pretty}\n\n"
        "请先运行：bash scripts/fetch-deps.sh")
endif()

# --------------------------------------------------------------- 编译选项
add_compile_options(-Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)

if(WHISPR_WERROR)
    add_compile_options(-Werror)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-O0 -g3)
endif()

# Objective-C 一律启用 ARC（M0-B 起的 audio_sys_mac.m 依赖它）
add_compile_options($<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)

if(WHISPR_ENABLE_ASAN)
    message(STATUS "WHISPR_ENABLE_ASAN=ON -> -fsanitize=address,undefined")
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=undefined)
    add_link_options(-fsanitize=address,undefined)
endif()

# --------------------------------------------------------------- 核心静态库
# core/src 下除入口 main.c 之外的全部源文件 + yyjson 实现编成一个静态库，
# 主程序与 core/tests 下的离线单测共用同一份编译产物和编译选项。
# 注意：.c 源文件只能出现在 add_library()/add_executable()/target_sources()
# 里，绝不能塞进 target_link_libraries() —— 后者会把 .c 当成“库”直接交给
# 链接器，既不编译也没有 -I/-w 选项（M0-A R1 的单测构建缺陷即源于此）。
file(GLOB WHISPR_CORE_SOURCES CONFIGURE_DEPENDS
     ${WHISPR_ROOT}/core/src/*.c
     ${WHISPR_ROOT}/core/src/*.cpp
     ${WHISPR_ROOT}/core/src/*.m
     ${WHISPR_ROOT}/core/src/*.mm)

set(WHISPR_ENTRY_SOURCE ${WHISPR_ROOT}/core/src/main.c)
list(REMOVE_ITEM WHISPR_CORE_SOURCES ${WHISPR_ENTRY_SOURCE})

add_library(whispr_core STATIC
    ${WHISPR_CORE_SOURCES}
    ${WHISPR_YYJSON_DIR}/yyjson.c)

target_include_directories(whispr_core PUBLIC
    ${WHISPR_ROOT}/core/include
    ${WHISPR_YYJSON_DIR}
    ${WHISPR_THIRD_PARTY}/miniaudio
    ${WHISPR_SHERPA_INCLUDE})

# 版本/采样率等编译期常量随库走（PUBLIC），主程序与单测自动继承同一套值
target_compile_definitions(whispr_core PUBLIC
    WHISPR_VERSION="${PROJECT_VERSION}"
    WHISPR_PROTO_VERSION=1
    WHISPR_SAMPLE_RATE=16000
    _DARWIN_C_SOURCE)

add_executable(whisper-core ${WHISPR_ENTRY_SOURCE})

set_target_properties(whisper-core PROPERTIES
    OUTPUT_NAME "whisper-core"
    # 保证 ./build/whisper-core 能直接跑（找到 third_party 里的 sherpa dylib）
    BUILD_RPATH "${WHISPR_SHERPA_LIBDIR}"
    INSTALL_RPATH "@executable_path/../Frameworks")

# yyjson 单独编译单元：关掉不必要的警告噪音
set_source_files_properties(${WHISPR_YYJSON_DIR}/yyjson.c
    PROPERTIES COMPILE_OPTIONS "-w")

# --------------------------------------------------------------- sherpa-onnx
add_library(sherpa-onnx-c-api SHARED IMPORTED GLOBAL)
set_target_properties(sherpa-onnx-c-api PROPERTIES
    IMPORTED_LOCATION "${WHISPR_SHERPA_CAPI}"
    INTERFACE_INCLUDE_DIRECTORIES "${WHISPR_SHERPA_INCLUDE}")

# 核心库自身不引用 sherpa 符号（M1 才会），但所有下游可执行文件都需要它
target_link_libraries(whispr_core PUBLIC sherpa-onnx-c-api)

# --------------------------------------------------------------- 系统框架/库
set(WHISPR_SYSTEM_FRAMEWORKS
    "-framework CoreAudio"
    "-framework AudioToolbox"
    "-framework AVFoundation"
    "-framework Foundation"
    "-framework CoreFoundation"
    "-framework CoreGraphics"        # CGPreflightScreenCaptureAccess（系统音频 TCC 探测）
    "-framework Accelerate"
    "-framework CoreMedia"
    "-framework ScreenCaptureKit")

target_link_libraries(whisper-core PRIVATE
    whispr_core
    ${WHISPR_SYSTEM_FRAMEWORKS})

# miniaudio 需要 CoreFoundation/AudioToolbox（上面已链接）；
# 若后续启用 Metal/CoreML 后端，再在此追加 "-framework Metal" "-framework CoreML"

# --------------------------------------------------------------- 单测
# 每个 core/tests/test_*.c 是一个独立可执行文件：只把自己的 .c 交给
# add_executable()，其余实现（whispr_types.c / yyjson.c / 未来的音频层）
# 全部通过链接 whispr_core 静态库获得，包含路径与编译宏也随之继承。
if(WHISPR_BUILD_TESTS AND EXISTS ${WHISPR_ROOT}/core/tests)
    file(GLOB WHISPR_TEST_SOURCES CONFIGURE_DEPENDS ${WHISPR_ROOT}/core/tests/test_*.c)
    foreach(_test_src ${WHISPR_TEST_SOURCES})
        get_filename_component(_test_name ${_test_src} NAME_WE)
        add_executable(${_test_name} ${_test_src})
        # 复用同一份系统框架列表：M0-B 引入 audio_sys_mac.m 后单测自动跟上
        target_link_libraries(${_test_name} PRIVATE
            whispr_core
            ${WHISPR_SYSTEM_FRAMEWORKS})
        set_target_properties(${_test_name} PROPERTIES
            BUILD_RPATH "${WHISPR_SHERPA_LIBDIR}")
        add_test(NAME ${_test_name} COMMAND ${_test_name})
    endforeach()
endif()

# --------------------------------------------------------------- 便利目标
add_custom_target(fetch-deps
    COMMAND bash ${WHISPR_ROOT}/scripts/fetch-deps.sh
    COMMENT "拉取固定版本第三方依赖到 third_party/"
    USES_TERMINAL)

add_custom_target(install-helper
    COMMAND bash ${WHISPR_ROOT}/scripts/install-helper.sh
    DEPENDS whisper-core
    COMMENT "组装并 ad-hoc 签名 WhisperCore.app"
    USES_TERMINAL)

add_custom_target(fetch-models
    COMMAND bash ${WHISPR_ROOT}/scripts/fetch-models.sh
    COMMENT "下载默认模型到 ~/.whispr/models/"
    USES_TERMINAL)

# --------------------------------------------------------------- 摘要
message(STATUS "")
message(STATUS "emacs-whispr ${PROJECT_VERSION}")
message(STATUS "  构建类型     : ${CMAKE_BUILD_TYPE}")
message(STATUS "  架构         : ${CMAKE_OSX_ARCHITECTURES}")
message(STATUS "  部署目标     : ${CMAKE_OSX_DEPLOYMENT_TARGET}")
message(STATUS "  ASan/UBSan   : ${WHISPR_ENABLE_ASAN}")
message(STATUS "  入口源文件   : ${WHISPR_ENTRY_SOURCE}")
message(STATUS "  核心库源文件 : ${WHISPR_CORE_SOURCES}")
message(STATUS "  sherpa-onnx  : ${WHISPR_SHERPA_CAPI}")
message(STATUS "")
