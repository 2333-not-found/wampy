# libs/ffmpeg/CMakeLists.txt

# 设置 FFmpeg 源码/构建根目录
set(FFMPEG_ROOT ${CMAKE_CURRENT_SOURCE_DIR})

# 根据是否交叉编译选择对应的构建目录
# 对应 Makefile.ffmpeg 中的路径定义
#if(CMAKE_CROSSCOMPILING)
    set(FFMPEG_BUILD_DIR ${FFMPEG_ROOT}/build-arm/install)
#else()
#    set(FFMPEG_BUILD_DIR ${FFMPEG_ROOT}/build-x86/install)
#endif()

# 校验核心库文件是否存在，防止编译时才报错
if(NOT EXISTS ${FFMPEG_BUILD_DIR}/lib/libavcodec.so)
    message(FATAL_ERROR "FFmpeg libraries not found at: ${FFMPEG_BUILD_DIR}/lib\n"
                        "Please run: make -C libs -f Makefile.ffmpeg first.")
endif()

# --- 定义导入的动态库 ---

# avutil (基础库，通常被其他库依赖)
add_library(ffmpeg_avutil SHARED IMPORTED)
set_target_properties(ffmpeg_avutil PROPERTIES
    IMPORTED_LOCATION "${FFMPEG_BUILD_DIR}/lib/libavutil.so"
    INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_BUILD_DIR}/include"
)

# avcodec (解码核心)
add_library(ffmpeg_avcodec SHARED IMPORTED)
set_target_properties(ffmpeg_avcodec PROPERTIES
    IMPORTED_LOCATION "${FFMPEG_BUILD_DIR}/lib/libavcodec.so"
    INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_BUILD_DIR}/include"
    INTERFACE_LINK_LIBRARIES "ffmpeg_avutil"
)

# avformat (封装格式/解复用)
add_library(ffmpeg_avformat SHARED IMPORTED)
set_target_properties(ffmpeg_avformat PROPERTIES
    IMPORTED_LOCATION "${FFMPEG_BUILD_DIR}/lib/libavformat.so"
    INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_BUILD_DIR}/include"
    INTERFACE_LINK_LIBRARIES "ffmpeg_avcodec;ffmpeg_avutil"
)

# swscale (图像缩放/颜色空间转换)
add_library(ffmpeg_swscale SHARED IMPORTED)
set_target_properties(ffmpeg_swscale PROPERTIES
    IMPORTED_LOCATION "${FFMPEG_BUILD_DIR}/lib/libswscale.so"
    INTERFACE_INCLUDE_DIRECTORIES "${FFMPEG_BUILD_DIR}/include"
    INTERFACE_LINK_LIBRARIES "ffmpeg_avutil"
)

# --- 汇总接口库 ---
# 主程序只需要 target_link_libraries(myapp PRIVATE ffmpeg) 即可
add_library(ffmpeg INTERFACE)
target_link_libraries(ffmpeg INTERFACE
    ffmpeg_avformat
    ffmpeg_avcodec
    ffmpeg_swscale
    ffmpeg_avutil
)

# 针对嵌入式 Linux，FFmpeg 通常还需要链接数学库和线程库
if(UNIX)
    target_link_libraries(ffmpeg INTERFACE m pthread dl)
endif()