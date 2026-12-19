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
#     third_party/whisper.cpp/            （源码，可选：没有就退回单引擎）
#
#   常用命令：
#     bash scripts/fetch-deps.sh
#     cmake -B build -G Ninja && cmake --build build
#     cmake -B build -G Ninja -DWHISPR_ENABLE_ASAN=ON      # ASan/UBSan 调试构建
#     bash scripts/install-helper.sh                        # 组装并签名 WhisperCore.app
# =============================================================================
cmake_minimum_required(VERSION 3.20)

project(emacs-whispr
        VERSION 0.5.0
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
option(WHISPR_ENABLE_APPLE_SPEECH "在 macOS 26+ SDK 上启用 Apple SpeechAnalyzer ANE 引擎" ON)
option(WHISPR_BUILD_TESTS "构建 core/tests 下的离线单测" ON)
# 单个 CTest 用例的硬超时（秒）。既覆盖正常加载 1.2 GB ONNX 模型的最慢用例，
# 又保证任何“挂死”都会在有限时长内变成 FAIL 而不是让门禁卡住。
set(WHISPR_TEST_TIMEOUT_SEC 900 CACHE STRING "单个 CTest 用例的硬超时（秒）")
option(WHISPR_WERROR "把编译警告视为错误" OFF)

# --------------------------------------------------------------- 依赖存在性检查
set(WHISPR_MINIAUDIO_HEADER ${WHISPR_THIRD_PARTY}/miniaudio/miniaudio.h)
set(WHISPR_YYJSON_DIR      ${WHISPR_THIRD_PARTY}/yyjson)
set(WHISPR_SHERPA_DIR      ${WHISPR_THIRD_PARTY}/sherpa-onnx)
set(WHISPR_SHERPA_INCLUDE  ${WHISPR_SHERPA_DIR}/include)
set(WHISPR_SHERPA_LIBDIR   ${WHISPR_SHERPA_DIR}/lib)
set(WHISPR_SHERPA_CAPI     ${WHISPR_SHERPA_LIBDIR}/libsherpa-onnx-c-api.dylib)
set(WHISPR_WHISPER_DIR     ${WHISPR_THIRD_PARTY}/whisper.cpp)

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

# --------------------------------------------------------------- whisper.cpp 探测
# whisper.cpp 是可选依赖（M3）：没拉下来时整个项目退回单引擎（SenseVoice），
# 而不是构建失败。真正把它编进来在下面的 add_subdirectory 里，
# 这里只先定好“有 / 没有”，因为源文件列表要据此过滤。
set(WHISPR_HAS_WHISPER_CPP 0)
if(EXISTS ${WHISPR_WHISPER_DIR}/CMakeLists.txt
   AND EXISTS ${WHISPR_WHISPER_DIR}/include/whisper.h)
    set(WHISPR_HAS_WHISPER_CPP 1)
endif()

if(_missing)
    string(REPLACE ";" "\n    " _missing_pretty "${_missing}")
    message(FATAL_ERROR
        "缺少第三方依赖：\n    ${_missing_pretty}\n\n"
        "请先运行：bash scripts/fetch-deps.sh")
endif()

# --------------------------------------------------------------- 编译选项
# **关键：所有 Clang 专属选项都必须用 $<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>
# 包起来。** 一旦启用 Swift（WHISPR_ENABLE_APPLE_SPEECH=ON），add_compile_options
# 会把选项原样交给 swiftc，而 swiftc 完全不认识 -Wall / -Wno-unused-parameter /
# -Werror / -O0 -g3 / -fsanitize=address,undefined 里的 Clang 语法（直接报
# "unknown argument" 编译失败）。Swift 侧需要的 ASan 开关单独映射。
set(_whispr_clang_langs "$<COMPILE_LANGUAGE:C,CXX,OBJC,OBJCXX>")

add_compile_options(
    $<${_whispr_clang_langs}:-Wall>
    $<${_whispr_clang_langs}:-Wextra>
    $<${_whispr_clang_langs}:-Wno-unused-parameter>
    $<${_whispr_clang_langs}:-Wno-missing-field-initializers>)

if(WHISPR_WERROR)
    add_compile_options($<${_whispr_clang_langs}:-Werror>)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options($<${_whispr_clang_langs}:-O0>
                        $<${_whispr_clang_langs}:-g3>)
endif()

# Objective-C 一律启用 ARC（M0-B 起的 audio_sys_mac.m 依赖它）
add_compile_options($<$<COMPILE_LANGUAGE:OBJC>:-fobjc-arc>)

if(WHISPR_ENABLE_ASAN)
    message(STATUS "WHISPR_ENABLE_ASAN=ON -> -fsanitize=address,undefined")
    add_compile_options(
        $<${_whispr_clang_langs}:-fsanitize=address,undefined>
        $<${_whispr_clang_langs}:-fno-omit-frame-pointer>
        $<${_whispr_clang_langs}:-fno-sanitize-recover=undefined>)
    add_link_options(-fsanitize=address,undefined)
endif()

# ------------------------------------------------- Swift / Apple Speech 探测
# 第 4 引擎 "apple" 需要 macOS 26+ 的 Speech.framework Swift 接口
# （SpeechAnalyzer / SpeechTranscriber / AssetInventory），因此：
#   * 部署目标保持 14.0 不变（Swift 侧全部 @available(macOS 26.0, *) 守卫）；
#   * 只有 swiftc + SDK >= 26 同时满足时才 enable_language(Swift)，
#     老 SDK 上自动降级为 WHISPR_HAS_APPLE_SPEECH=0，零破坏编译。
set(WHISPR_HAS_APPLE_SPEECH 0)

if(WHISPR_ENABLE_APPLE_SPEECH AND APPLE)
    find_program(WHISPR_SWIFTC NAMES swiftc)
    execute_process(COMMAND xcrun --show-sdk-version
                    OUTPUT_VARIABLE _whispr_sdk_version
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(NOT _whispr_sdk_version)
        set(_whispr_sdk_version "0")
    endif()
    # SDK 版本主号（"27.3" -> "27"）：>= 26 才有 SpeechAnalyzer Swift 接口
    string(REGEX MATCH "^[0-9]+" _whispr_sdk_major "${_whispr_sdk_version}")

    # CMake 的 Swift 支持只完整实现了 Ninja 生成器（其它生成器上
    # `enable_language(Swift)` 会抛出没有上下文的
    # "CMAKE_Swift_COMPILER not set, after EnableLanguage"）。
    # 这里提前拦下来给一句可读的话，并自动降级到 stub，不让用户对着
    # 那句内部报错发呆。
    set(_whispr_swift_generator_ok FALSE)
    if(CMAKE_GENERATOR MATCHES "Ninja")
        set(_whispr_swift_generator_ok TRUE)
    endif()

    if(WHISPR_SWIFTC AND _whispr_sdk_major GREATER_EQUAL 26
       AND NOT _whispr_swift_generator_ok)
        message(WARNING
            "Apple SpeechAnalyzer 需要 Swift 编译器，而 CMake 的 Swift 支持只完整支持 Ninja 生成器：\n"
            "  当前生成器 : ${CMAKE_GENERATOR}\n"
            "  处理方式   : 自动关闭 apple 引擎（WHISPR_HAS_APPLE_SPEECH=0），其余功能不受影响。\n"
            "  想启用它   : 删掉现有构建目录后用 Ninja 重新配置，例如\n"
            "               cmake -S . -B build -G Ninja\n"
            "               cmake --build build")
    endif()

    if(WHISPR_SWIFTC AND _whispr_sdk_major GREATER_EQUAL 26
       AND _whispr_swift_generator_ok)
        enable_language(Swift)
        set(WHISPR_HAS_APPLE_SPEECH 1)

        # 只记录 swiftc 路径用于日志；刻意不推导、不注入 toolchain 的
        # lib/swift/macosx 链接目录（那会变成交付物里的绝对 LC_RPATH）。
        execute_process(COMMAND xcrun --toolchain default --find swiftc
                        OUTPUT_VARIABLE _whispr_xcrun_swiftc
                        OUTPUT_STRIP_TRAILING_WHITESPACE
                        ERROR_QUIET)
        if(NOT _whispr_xcrun_swiftc)
            set(_whispr_xcrun_swiftc "${WHISPR_SWIFTC}")
        endif()

        message(STATUS "Apple SpeechAnalyzer : ON（swiftc=${_whispr_xcrun_swiftc}, SDK=${_whispr_sdk_version}）")
    elseif(WHISPR_SWIFTC AND _whispr_sdk_major GREATER_EQUAL 26)
        message(STATUS "Apple SpeechAnalyzer : OFF（生成器 ${CMAKE_GENERATOR} 不支持 Swift，请用 -G Ninja）")
    else()
        message(STATUS "Apple SpeechAnalyzer : OFF（swiftc=${WHISPR_SWIFTC}, SDK=${_whispr_sdk_version} < 26）")
    endif()
else()
    message(STATUS "Apple SpeechAnalyzer : OFF（WHISPR_ENABLE_APPLE_SPEECH=OFF 或非 Apple 平台）")
endif()

# --------------------------------------------------------------- 核心静态库
# core/src 下除入口 main.c 之外的全部源文件 + yyjson 实现编成一个静态库，
# 主程序与 core/tests 下的离线单测共用同一份编译产物和编译选项。
# 注意：.c 源文件只能出现在 add_library()/add_executable()/target_sources()
# 里，绝不能塞进 target_link_libraries() —— 后者会把 .c 当成“库”直接交给
# 链接器，既不编译也没有 -I/-w 选项（M0-A R1 的单测构建缺陷即源于此）。
# 包含 V2-2 真流式预览引擎 core/src/engine_streaming_zh_en.c（随 glob 自动纳入）
file(GLOB WHISPR_CORE_SOURCES CONFIGURE_DEPENDS
     ${WHISPR_ROOT}/core/src/*.c
     ${WHISPR_ROOT}/core/src/*.cpp
     ${WHISPR_ROOT}/core/src/*.m
     ${WHISPR_ROOT}/core/src/*.mm)

set(WHISPR_ENTRY_SOURCE ${WHISPR_ROOT}/core/src/main.c)
list(REMOVE_ITEM WHISPR_CORE_SOURCES ${WHISPR_ENTRY_SOURCE})
# engine_whisper.cpp 直接 include whisper.h：没有 third_party/whisper.cpp 时
# 必须从源文件里拿掉，否则单引擎构建会直接编译失败。
if(NOT WHISPR_HAS_WHISPER_CPP)
    list(REMOVE_ITEM WHISPR_CORE_SOURCES ${WHISPR_ROOT}/core/src/engine_whisper.cpp)
endif()

add_library(whispr_core STATIC
    ${WHISPR_CORE_SOURCES}
    ${WHISPR_YYJSON_DIR}/yyjson.c)

# **链接/归档语言必须是 C。** whispr_core 链接了 Swift 静态库
# whispr_apple_speech，若不锁定，CMake 会把 libwhispr_core.a 的归档步骤交给
# swift-driver（Swift_STATIC_LIBRARY_LINKER），于是 PUBLIC 的 C 宏
# （-DWHISPR_SAMPLE_RATE=16000 等）被喂给 swiftc，每个都刷一条
# “conditional compilation flags do not have values in Swift”警告。
# 纯 C 源文件就应该用 libtool 归档。
set_target_properties(whispr_core PROPERTIES LINKER_LANGUAGE C)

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

# ------------------------------------------------- 第 4 引擎：Swift 独立静态库
# 把 Swift 桥接完全隔离在独立静态库里：
#   * 只编 core/src/apple_speech_bridge.swift，绝不把 -DWHISPR_PROTO_VERSION=1
#     等 C 宏、-I 路径或 Clang 警告选项泄漏给 swiftc；
#   * 只对 whispr_core PRIVATE 链接，whisper-core 与 core/tests/test_* 通过
#     whispr_core 的链接接口自动拿到 Swift 运行时的解析信息；
#   * 弱链接 Speech.framework（部署目标 14.0 上老系统照样能启动）并加
#     /usr/lib/swift rpath（系统固定路径，install-helper 白名单放行）。
if(WHISPR_HAS_APPLE_SPEECH)
    add_library(whispr_apple_speech STATIC
        ${WHISPR_ROOT}/core/src/apple_speech_bridge.swift)

    set_target_properties(whispr_apple_speech PROPERTIES
        OUTPUT_NAME "whispr_apple_speech")

    # **Swift 侧必须显式带部署目标。** CMake 的 Swift 规则不会把
    # CMAKE_OSX_DEPLOYMENT_TARGET 自动翻译成 -target，swiftc 于是按宿主机
    # 版本（实测 macOS 27.3）编出的 .o 里记的是 minos=27.3；随后每个 C 目标
    # 以 14.0 链接时都会报 “built for newer 'macOS' version (27.3)”。
    # 显式写 -target 后 Swift 对象与 C 对象的最低系统版本一致（14.0）。
    target_compile_options(whispr_apple_speech PRIVATE
        "$<$<COMPILE_LANGUAGE:Swift>:-target;${CMAKE_OSX_ARCHITECTURES}-apple-macos${CMAKE_OSX_DEPLOYMENT_TARGET}>")

    # 刻意**不**把 toolchain 的 lib/swift/macosx 加进链接目录：CMake 会把它变成
    # 下游可执行文件里的一条绝对 LC_RPATH（/Applications/Xcode.app/…），而这
    # 正是交付物要排除的构建机路径。Swift 运行时的 autolink 条目由 SDK 里的
    # stub（MacOSX.sdk/usr/lib/swift）解析，运行期再走下面这条系统 rpath。

    target_link_options(whispr_apple_speech INTERFACE
        "-Wl,-weak_framework,Speech"
        "-Wl,-rpath,/usr/lib/swift")

    if(WHISPR_ENABLE_ASAN)
        # swiftc 只认 -sanitize=address（不认 -fsanitize=address,undefined）
        target_compile_options(whispr_apple_speech PRIVATE
            $<$<COMPILE_LANGUAGE:Swift>:-sanitize=address>)
        # -sanitize=address 是 Swift 驱动的私有语法，clang 不认识。下游可执行
        # 文件一律用 C 驱动链接（-fsanitize=address,undefined 由全局
        # add_link_options 给出），所以这条只能对真正的 Swift 链接步骤生效。
        target_link_options(whispr_apple_speech INTERFACE
            "$<$<LINK_LANG_AND_ID:Swift,AppleClang>:-sanitize=address>")
    endif()

    target_link_libraries(whispr_core PRIVATE whispr_apple_speech)

    target_compile_definitions(whispr_core PUBLIC
        WHISPR_HAS_APPLE_SPEECH=1)
else()
    # stub（core/src/apple_speech_bridge_stub.c）随 glob 编进 whispr_core
    target_compile_definitions(whispr_core PUBLIC
        WHISPR_HAS_APPLE_SPEECH=0)
endif()

add_executable(whisper-core ${WHISPR_ENTRY_SOURCE})

# 链接语言**必须是 C**：一旦 CMake 把 Swift 当成链接驱动（因为链了 Swift
# 静态库），它会把 -D/-I 与环境里的 C 宏重新喂给 swiftc，并让 -Wl,xxx 变成
# "unknown argument"。C 驱动 + 纯 C 源文件才是正确组合；Swift 运行时的
# autolink（libswiftCore / libswift_Concurrency）由 clang 正常解析。
set_target_properties(whisper-core PROPERTIES
    LINKER_LANGUAGE C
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
    "-framework ScreenCaptureKit"
    "-framework IOKit"              # IOPMAssertion 防休眠 + AppleClamshellState 合盖查询
    "-framework Metal"               # whisper.cpp ggml-metal 后端
    "-framework MetalKit")

# --------------------------------------------------------------- whisper.cpp（M3）
# 以 add_subdirectory 静态集成，编成 libwhisper.a + libggml*.a 直接进二进制：
# 交付物只有 WhisperCore.app 自己（不新增 dylib），也没有构建目录残留。
#
# 关键点：GGML_METAL_EMBED_LIBRARY=ON 把 Metal 着色器源码以 .incbin 方式嵌进
# 静态库的 __DATA,__ggml_metallib 段，运行时由 Metal 自行编译 —— 因此
# WhisperCore.app 脱离构建目录（third_party/ 都不在）依然能用 GPU。
# 反例是不加这个开关：ggml 会去 CMAKE_RUNTIME_OUTPUT_DIRECTORY 里找
# *.metallib / kernels/*.h，离开 build/ 就退化成 CPU。
if(WHISPR_HAS_WHISPER_CPP)
    message(STATUS "whisper.cpp : ${WHISPR_WHISPER_DIR}（Metal GPU 已启用）")

    # 这些是 whisper.cpp / ggml 的缓存选项，必须在 add_subdirectory 之前设好
    set(BUILD_SHARED_LIBS        OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_IS_DEV     OFF CACHE BOOL "" FORCE)   # tag 发布版，版本号不带 -dev
    set(WHISPER_BUILD_TESTS      OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_EXAMPLES   OFF CACHE BOOL "" FORCE)
    set(WHISPER_BUILD_SERVER     OFF CACHE BOOL "" FORCE)
    set(WHISPER_ALL_WARNINGS     OFF CACHE BOOL "" FORCE)   # 第三方警告噪音不参与我们的门禁
    set(WHISPER_FATAL_WARNINGS   OFF CACHE BOOL "" FORCE)
    set(WHISPER_COREML           OFF CACHE BOOL "" FORCE)   # CoreML 需要额外的 .mlmodelc，M3 不用
    set(GGML_METAL               ON  CACHE BOOL "" FORCE)
    set(GGML_METAL_EMBED_LIBRARY ON  CACHE BOOL "" FORCE)   # 着色器内嵌，保证 .app 里能跑 GPU
    set(GGML_METAL_NDEBUG        ON  CACHE BOOL "" FORCE)

    add_subdirectory(${WHISPR_WHISPER_DIR}
                     ${CMAKE_BINARY_DIR}/third_party/whisper.cpp
                     EXCLUDE_FROM_ALL)

    # 静态库 + 头文件 + WHISPR_HAS_WHISPER_CPP 宏一起 PUBLIC 出去：
    # 主程序与 core/tests 下的单测自动拿到同一套 ABI/开关。
    target_include_directories(whispr_core PUBLIC ${WHISPR_WHISPER_DIR}/include)
    target_link_libraries(whispr_core PUBLIC whisper)

    # 本项目全局开了 ARC（audio_sys_mac.m 依赖它），但 ggml 的 .m 文件是
    # 手写 retain/release 的 MRC 代码 —— 必须在第三方目标上关回去。
    #
    # 这里列举的是 whisper.cpp v1.9.6 会建出来的全部库目标（含各个 ggml
    # 后端）；新版本多出目标时漏掉只会退化成“多几条警告”，不影响功能。
    set(_whispr_whisper_targets
        whisper parakeet
        ggml ggml-base ggml-cpu ggml-metal ggml-blas)
    foreach(_t ${_whispr_whisper_targets})
        if(TARGET ${_t})
            target_compile_options(${_t} PRIVATE
                $<$<COMPILE_LANGUAGE:OBJC>:-fno-objc-arc>)
        endif()
    endforeach()

    # ASan/UBSan 只覆盖本项目代码：ggml 的量化/矩阵代码大量依赖显式对齐与
    # 位运算，全局插桩既不会带来实际收益，也会把第三方代码里已知的
    # UB 当成我们的构建失败。链接期仍然有 ASan 运行时（跨库 malloc 照样能抓）。
    if(WHISPR_ENABLE_ASAN)
        foreach(_t ${_whispr_whisper_targets})
            if(TARGET ${_t})
                target_compile_options(${_t} PRIVATE
                    -fno-sanitize=address,undefined)
            endif()
        endforeach()
    endif()
    if(WHISPR_WERROR)
        foreach(_t ${_whispr_whisper_targets})
            if(TARGET ${_t})
                target_compile_options(${_t} PRIVATE -Wno-error)
            endif()
        endforeach()
    endif()
else()
    message(STATUS "whisper.cpp : 未找到（Whisper 引擎不可用，仅 SenseVoice）")
endif()

# 无论有没有 whisper.cpp，下游都能用同一个宏判断引擎是否编进来了
target_compile_definitions(whispr_core PUBLIC
    WHISPR_HAS_WHISPER_CPP=${WHISPR_HAS_WHISPER_CPP})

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
    # test_v2_denoiser_and_whisper.c / test_v2_streaming_online.c 等由 glob 自动纳入
    file(GLOB WHISPR_TEST_SOURCES CONFIGURE_DEPENDS ${WHISPR_ROOT}/core/tests/test_*.c)
    foreach(_test_src ${WHISPR_TEST_SOURCES})
        get_filename_component(_test_name ${_test_src} NAME_WE)
        add_executable(${_test_name} ${_test_src})
        # 复用同一份系统框架列表：M0-B 引入 audio_sys_mac.m 后单测自动跟上
        target_link_libraries(${_test_name} PRIVATE
            whispr_core
            ${WHISPR_SYSTEM_FRAMEWORKS})
        set_target_properties(${_test_name} PROPERTIES
            LINKER_LANGUAGE C          # 同上：链了 Swift 静态库也保持 clang 驱动
            BUILD_RPATH "${WHISPR_SHERPA_LIBDIR}")
        add_test(NAME ${_test_name} COMMAND ${_test_name})
        # **每个单测都带硬超时。** 单测内部含有起子进程 / 等 ANE 转写的同步
        # 等待，任何一处回归成无界阻塞时，CTest 必须能在有限时长内失败退出，
        # 而不是让门禁永久挂住（V4-3 曾出现父进程卡 wait4 的收尾竞态）。
        set_tests_properties(${_test_name} PROPERTIES
            TIMEOUT ${WHISPR_TEST_TIMEOUT_SEC})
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
if(WHISPR_HAS_WHISPER_CPP)
    message(STATUS "  whisper.cpp  : ${WHISPR_WHISPER_DIR}（WHISPR_HAS_WHISPER_CPP=1, Metal=ON, embed=ON）")
else()
    message(STATUS "  whisper.cpp  : 不可用（WHISPR_HAS_WHISPER_CPP=0）")
endif()
if(WHISPR_HAS_APPLE_SPEECH)
    message(STATUS "  apple(ANE)   : ON（WHISPR_HAS_APPLE_SPEECH=1, Speech 弱链接, /usr/lib/swift）")
else()
    message(STATUS "  apple(ANE)   : 不可用（WHISPR_HAS_APPLE_SPEECH=0）")
endif()
message(STATUS "")
