#ifndef WAMPY_VIDEO_PLAYER_H
#define WAMPY_VIDEO_PLAYER_H

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "connector/connector.h"
#include "util/dlog.h"

// Forward declarations for FFmpeg
struct AVFormatContext;
struct AVCodecContext;
struct SwsContext;
struct AVFrame;
struct AVPacket;

// OpenGL
typedef unsigned int GLuint;
typedef unsigned int GLenum;
typedef int GLint;

namespace VideoPlayer {

    // ============================================================================
    // 配置常量
    // ============================================================================
    namespace Config {
        constexpr int LOG_INTERVAL_FRAMES = 30;      // 日志输出间隔（帧数）
        constexpr double DEFAULT_FPS = 25.0;         // 默认帧率
        constexpr int MAX_RENDER_WIDTH = 800;        // 最大渲染宽度
        constexpr int MAX_RENDER_HEIGHT = 600;       // 最大渲染高度
        
        // Auto Decode-Only 阈值
        constexpr int DECODE_ONLY_THRESHOLD_MS = -150;  // 落后150ms时触发
        constexpr int DECODE_ONLY_RECOVER_MS = -50;     // 恢复到-50ms时退出
    } // namespace Config

    // ============================================================================
    // 视频信息
    // ============================================================================
    struct VideoInfo {
        std::string codecName;
        std::string pixelFormat;
        int width = 0;
        int height = 0;
        int renderWidth = 0;
        int renderHeight = 0;
        double fps = 0.0;
        int64_t bitrate = 0;
        int64_t duration = 0;
    };

    // ============================================================================
    // 音频信息
    // ============================================================================
    struct AudioInfo {
        std::string codecName;
        int sampleRate = 0;
        int channels = 0;
        int64_t bitrate = 0;
    };

    // ============================================================================
    // 播放器核心类
    // ============================================================================
    class Player {
    public:
        Player();
        ~Player();

        Player(const Player&) = delete;
        Player& operator=(const Player&) = delete;

        // === 视频加载 ===
        bool Load(const std::string& path);
        void Unload();
        bool IsLoaded() const { return isLoaded_; }

        // === 播放控制 ===
        void Play();
        void Pause();
        void Stop();
        bool IsPlaying() const { return isPlaying_; }

        // === 逐帧步进（仅在暂停状态下有效）===
        void StepForward();
        void StepBackward();

        // === Connector 集成 ===
        void SetConnector(Connector* conn) { connector_ = conn; }

        // === 纹理更新（主线程调用）===
        void UpdateTexture();

        // === 获取信息 ===
        GLuint GetTexture() const { return texture_; }
        int GetWidth() const { return width_; }
        int GetHeight() const { return height_; }
        double GetFPS() const { return fps_; }
        bool HasAudio() const { return hasAudio_; }
        const VideoInfo& GetVideoInfo() const { return videoInfo_; }
        const AudioInfo& GetAudioInfo() const { return audioInfo_; }
        const std::string& GetCurrentPath() const { return currentVideoPath_; }
        
        void SetDecodeOnly(bool enable) { decodeOnly_ = enable; }
        bool GetDecodeOnly() const { return decodeOnly_; }
        
        void SetVideoVisible(bool visible) { videoVisible_ = visible; }
        bool GetVideoVisible() const { return videoVisible_; }

        // === 统计信息 ===
        int GetDisplayedFrames() const { return displayedFrames_; }
        int GetSkippedFrames() const { return skippedFrames_; }
        int GetVideoPositionMs() const;      // 实际 PTS (videoPos)
        int GetExpectedVideoMs() const;      // 期望位置 (expectedVideoPos)
        int GetAudioPositionS() const;       // 音频位置（秒）
        int GetDiffMs() const;               // diff = videoPos - expectedVideoPos
        double GetCurrentFPS() const;

        // === 配置 ===
        void SetEnableFrameskip(bool enable) { enableFrameskip_ = enable; }
        void SetControlAudio(bool enable) { controlAudio_ = enable; }
        void SetDisableFrameDelay(bool disable);
        void SetDiffOffset(int offsetMs) { diffOffsetMs_ = offsetMs; }
        void SetShowDebugInfo(bool show) { showDebugInfo_ = show; }
        void SetEnableAutoDecodeOnly(bool enable) { enableAutoDecodeOnly_ = enable; }

        bool GetEnableFrameskip() const { return enableFrameskip_; }
        bool GetControlAudio() const { return controlAudio_; }
        bool GetDisableFrameDelay() const { return disableFrameDelay_; }
        int GetDiffOffset() const { return diffOffsetMs_; }
        bool GetShowDebugInfo() const { return showDebugInfo_; }
        bool GetEnableAutoDecodeOnly() const { return enableAutoDecodeOnly_; }
        bool IsInAutoDecodeOnlyMode() const { return inAutoDecodeOnlyMode_; }

        bool GetShouldDelay() const {
            return !disableFrameDelay_ && !disableFrameDelayUntilSync_;
        }
        bool GetDisableFrameDelayUntilSync() const {
            return disableFrameDelayUntilSync_;
        }

        void SetForceSwsScale(bool force) { forceSwsScale_ = force; }
        bool GetForceSwsScale() const { return forceSwsScale_; }

    private:
        // FFmpeg 上下文
        struct DecoderContext {
            AVFormatContext* formatCtx = nullptr;
            AVCodecContext* videoCodecCtx = nullptr;
            AVCodecContext* audioCodecCtx = nullptr;
            SwsContext* swsCtx = nullptr;
            int videoStreamIndex = -1;
            int audioStreamIndex = -1;
            AVFrame* frame = nullptr;
            AVPacket* packet = nullptr;
            double timeBase = 0.0;

            // 原始视频尺寸
            int originalWidth = 0;
            int originalHeight = 0;
        };

        // 内部方法
        void RenderLoop();
        bool DecodeNextFrame(bool flush = false);
        void HandleSync();
        void ResetCounters();
        void CleanupFFmpeg();
        void DoSeekToFrame(int64_t targetMs);
        int GetActualVideoPtsMs() const;
        void CalculateRenderDimensions();
        void UpdateAutoDecodeOnlyState();
        bool CopyCurrentFrameToReadyBuffer();   // 将当前帧写入三重缓冲并标记 ready

        // YUV 着色器相关
        void InitYuvResources(int w, int h);
        void CleanupYuvResources();
        void RenderYuvToRgbTexture();
        GLuint CompileShader(GLenum type, const char* source);
        GLuint LinkProgram(GLuint vertShader, GLuint fragShader);

        DecoderContext decoder_;

        // 状态
        bool isLoaded_;
        std::atomic<bool> isPlaying_;
        std::atomic<bool> shouldStop_;
        std::thread renderThread_;

        // OpenGL 纹理格式
        GLuint texture_;
        GLenum textureInternalFormat_;  // 内部格式（如 GL_RGB）
        GLenum textureFormat_;          // 像素格式（如 GL_RGB）
        GLenum textureType_;            // 数据类型（如 GL_UNSIGNED_BYTE）
        int bytesPerPixel_;             // 每像素字节数

        // 尺寸信息
        int width_;          // 渲染宽度（缩放后）
        int height_;         // 渲染高度（缩放后）
        double fps_;
        bool hasAudio_;

        // ✅ 原有三重缓冲（RGB 模式用）
        uint8_t* frameBuffer_[3];

        // ✅ YUV 三重缓冲
        bool useYuvShader_;
        uint8_t* planeY_[3];
        uint8_t* planeU_[3];
        uint8_t* planeV_[3];
        int yStride_, uStride_, vStride_;
        int uvWidth_, uvHeight_;

        GLuint texY_, texU_, texV_;
        GLuint yuvFbo_;
        GLuint yuvProgram_;
        GLuint yuvVbo_;  // ✅ 静态 VBO 避免每帧创建
        GLint locY_, locU_, locV_;

        std::atomic<int> writingBuffer_;
        std::atomic<int> readyBuffer_;      // 写完等待主线程读取的索引（-1表示无）
        std::atomic<int> displayingBuffer_; // 主线程正在使用的索引
        std::mutex swapMutex_;              // 保护缓冲区交换操作

        VideoInfo videoInfo_;
        AudioInfo audioInfo_;
        std::string currentVideoPath_;

        // 统计
        int displayedFrames_;
        int skippedFrames_;
        std::chrono::steady_clock::time_point fpsCalcStartTime_;
        int fpsFrameCount_;
        double currentFPS_;

        // 同步（基于系统时钟）
        std::chrono::steady_clock::time_point playStartTime_;
        int pausedPositionMs_;  // ✅ 新增：暂停时记录的位置（毫秒）

        // 配置
        bool enableFrameskip_;
        bool controlAudio_;
        bool disableFrameDelay_;
        bool disableFrameDelayUntilSync_; // 同步逻辑临时禁用延迟
        int diffOffsetMs_;                // 用户设定的同步容忍阈值
        bool showDebugInfo_;
        bool decodeOnly_;
        bool videoVisible_;
        bool enableAutoDecodeOnly_;
        bool inAutoDecodeOnlyMode_;
        bool forceSwsScale_;

        // Connector
        Connector* connector_;
    };

} // namespace VideoPlayer

#endif // WAMPY_VIDEO_PLAYER_H