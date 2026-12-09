#include "video_player.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>   // ✅ 新增：用于动态加载 libMali.so 中的符号

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#ifdef DESKTOP
#include <GL/gl.h>
#else
#include <GLES2/gl2.h>
#endif

namespace VideoPlayer {

    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
// ✅ 新增：Mali GPU FBO 专用函数指针声明
// ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
typedef void (*PFN_GENFRAMEBUFFERS)(GLsizei, GLuint*);
typedef void (*PFN_BINDFRAMEBUFFER)(GLenum, GLuint);
typedef void (*PFN_FRAMEBUFFERTEXTURE2D)(GLenum, GLenum, GLenum, GLuint, GLint);
typedef GLenum (*PFN_CHECKFRAMEBUFFERSTATUS)(GLenum);
typedef void (*PFN_DELETEFRAMEBUFFERS)(GLsizei, const GLuint*);
 
static PFN_GENFRAMEBUFFERS mali_glGenFramebuffers = nullptr;
static PFN_BINDFRAMEBUFFER mali_glBindFramebuffer = nullptr;
static PFN_FRAMEBUFFERTEXTURE2D mali_glFramebufferTexture2D = nullptr;
static PFN_CHECKFRAMEBUFFERSTATUS mali_glCheckFramebufferStatus = nullptr;
static PFN_DELETEFRAMEBUFFERS mali_glDeleteFramebuffers = nullptr;

    // ============================================================================
    // Constructor / Destructor
    // ============================================================================

    Player::Player()
        : isLoaded_(false), isPlaying_(false), shouldStop_(false),
        texture_(0), textureInternalFormat_(0), textureFormat_(0), textureType_(0), bytesPerPixel_(0),
        width_(0), height_(0), fps_(0.0), hasAudio_(false),
        writingBuffer_(0), readyBuffer_(-1), displayingBuffer_(1),
        displayedFrames_(0), skippedFrames_(0), fpsFrameCount_(0), currentFPS_(0.0),
        lastUploadMs_(0.0),
        currentPtsMs_(-1),
        steadyDiffMs_(0), steadyDiffValid_(false),
        pausedPositionMs_(0),
        enableFrameskip_(true), controlAudio_(true), disableFrameDelay_(false),
        disableFrameDelayUntilSync_(false), diffOffsetMs_(0), showDebugInfo_(false),
        decodeOnly_(false), videoVisible_(true), connector_(nullptr),
        useYuvShader_(false),
    forceSwsScale_(false), // ✅ 新增初始化
        yStride_(0), uStride_(0), vStride_(0), uvWidth_(0), uvHeight_(0),
        texY_{0, 0, 0}, texU_{0, 0, 0}, texV_{0, 0, 0}, texSet_(0),
        yuvFbo_(0), yuvProgram_(0), yuvVbo_(0),
        locY_(-1), locU_(-1), locV_(-1),
        imguiYuvProgram_(0), imguiProjLoc_(-1), imguiPosLoc_(-1), imguiUvLoc_(-1),
        imguiLocY_(-1), imguiLocU_(-1), imguiLocV_(-1),
        enableAutoDecodeOnly_(false), inAutoDecodeOnlyMode_(false) {

        frameBuffer_[0] = frameBuffer_[1] = frameBuffer_[2] = nullptr;
        planeY_[0] = planeY_[1] = planeY_[2] = nullptr;
        planeU_[0] = planeU_[1] = planeU_[2] = nullptr;
        planeV_[0] = planeV_[1] = planeV_[2] = nullptr;

        DLOG("VideoPlayer::Player created\n");        
    }

    Player::~Player() {
        Unload();
        DLOG("VideoPlayer::Player destroyed\n");
    }

    // ============================================================================
    // 着色器编译辅助函数
    // ============================================================================

    GLuint Player::CompileShader(GLenum type, const char* source) {
        GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);

        GLint success;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
        if (!success) {
            char log[512];
            glGetShaderInfoLog(shader, 512, nullptr, log);
            DLOG("Shader compilation failed (%s): %s\n",
                type == GL_VERTEX_SHADER ? "vertex" : "fragment", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    GLuint Player::LinkProgram(GLuint vertShader, GLuint fragShader) {
        GLuint program = glCreateProgram();
        glAttachShader(program, vertShader);
        glAttachShader(program, fragShader);

        // 绑定属性位置
        glBindAttribLocation(program, 0, "aPosition");
        glBindAttribLocation(program, 1, "aTexCoord");

        glLinkProgram(program);

        GLint success;
        glGetProgramiv(program, GL_LINK_STATUS, &success);
        if (!success) {
            char log[512];
            glGetProgramInfoLog(program, 512, nullptr, log);
            DLOG("Program linking failed: %s\n", log);
            glDeleteProgram(program);
            return 0;
        }
        return program;
    }

    // ============================================================================
    // YUV 资源初始化
    // ============================================================================

    void Player::InitYuvResources(int w, int h) {
        uvWidth_ = w / 2;
        uvHeight_ = h / 2;

        // 确保行对齐（ES 2.0 要求 4 字节对齐）
        yStride_ = (w + 3) & ~3;
        uStride_ = (uvWidth_ + 3) & ~3;
        vStride_ = (uvWidth_ + 3) & ~3;

        int ySize = yStride_ * h;
        int uvSize = uStride_ * uvHeight_;

        DLOG("Allocating YUV buffers: Y=%d bytes, U/V=%d bytes each (3 sets)\n",
            ySize, uvSize);
        DLOG("Total YUV memory: %.2f MB\n", (ySize + uvSize * 2) * 3 / 1024.0 / 1024.0);

        for (int i = 0; i < 3; ++i) {
            planeY_[i] = (uint8_t*)av_malloc(ySize);
            planeU_[i] = (uint8_t*)av_malloc(uvSize);
            planeV_[i] = (uint8_t*)av_malloc(uvSize);

            if (!planeY_[i] || !planeU_[i] || !planeV_[i]) {
                DLOG("YUV buffer allocation failed at index %d\n", i);
                CleanupYuvResources();
                return;
            }
        }

        DLOG("YUV buffers allocated: Y=[%p,%p,%p] U=[%p,%p,%p] V=[%p,%p,%p]\n",
            (void*)planeY_[0], (void*)planeY_[1], (void*)planeY_[2],
            (void*)planeU_[0], (void*)planeU_[1], (void*)planeU_[2],
            (void*)planeV_[0], (void*)planeV_[1], (void*)planeV_[2]);

        // 创建 Y/U/V 纹理
        auto createLuminanceTex = [](GLuint& tex, int texW, int texH) {
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

#ifdef DESKTOP
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RED, texW, texH, 0,
                GL_RED, GL_UNSIGNED_BYTE, nullptr);
#else
            glTexImage2D(GL_TEXTURE_2D, 0, GL_LUMINANCE, texW, texH, 0,
                GL_LUMINANCE, GL_UNSIGNED_BYTE, nullptr);
#endif

            GLenum err = glGetError();
            if (err != GL_NO_ERROR) {
                DLOG("Texture creation error: 0x%x\n", err);
            }
            };

        // ✅ 每组 plane 对应一组纹理，轮换使用，避免「写刚被采样过的纹理」造成同步等待
        for (int i = 0; i < kYuvTexSets; ++i) {
            createLuminanceTex(texY_[i], w, h);
            createLuminanceTex(texU_[i], uvWidth_, uvHeight_);
            createLuminanceTex(texV_[i], uvWidth_, uvHeight_);
        }

        DLOG("YUV textures created: %d sets, Y=%u (%dx%d) U=%u (%dx%d) V=%u (%dx%d)\n",
         kYuvTexSets, texY_[0], w, h, texU_[0], uvWidth_, uvHeight_, texV_[0], uvWidth_, uvHeight_);
    
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    // ✅ 终极防线：防止 Mali FBO 函数指针为空导致崩溃
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    if (!mali_glGenFramebuffers) {
        DLOG("[FATAL] Mali FBO functions are NULL! Aborting GPU path.\n");
        CleanupYuvResources();
        return; // ✅ 提前返回。外层 Load() 检测到 !yuvFbo_ 会自动回退到 sws_scale
    }
    
    // ✅ 使用 Mali 函数指针创建 FBO
    mali_glGenFramebuffers(1, &yuvFbo_);
    mali_glBindFramebuffer(GL_FRAMEBUFFER, yuvFbo_);
    mali_glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                                GL_TEXTURE_2D, texture_, 0);
    
    GLenum status = mali_glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        DLOG("FBO incomplete: 0x%x\n", status);
    } else {
        DLOG("FBO created successfully: %u (attached to texture %u)\n", yuvFbo_, texture_);
    }
    mali_glBindFramebuffer(GL_FRAMEBUFFER, 0);

        // 编译着色器
        const char* vertSrc = R"(
        #version 100
        attribute vec2 aPosition;
        attribute vec2 aTexCoord;
        varying vec2 vTexCoord;
        void main() {
            gl_Position = vec4(aPosition, 0.0, 1.0);
            vTexCoord = aTexCoord;
        })";

        const char* fragSrc = R"(
        #version 100
        precision mediump float;
        varying vec2 vTexCoord;
        uniform sampler2D uTextureY;
        uniform sampler2D uTextureU;
        uniform sampler2D uTextureV;
        void main() {
            float y = texture2D(uTextureY, vTexCoord).r;
            float u = texture2D(uTextureU, vTexCoord).r - 0.5;
            float v = texture2D(uTextureV, vTexCoord).r - 0.5;
            // BT.601 转换矩阵
            float r = y + 1.402 * v;
            float g = y - 0.344 * u - 0.714 * v;
            float b = y + 1.772 * u;
            gl_FragColor = vec4(r, g, b, 1.0);
        })";

        GLuint vertShader = CompileShader(GL_VERTEX_SHADER, vertSrc);
        GLuint fragShader = CompileShader(GL_FRAGMENT_SHADER, fragSrc);

        if (!vertShader || !fragShader) {
            DLOG("Shader compilation failed, aborting YUV init\n");
            if (vertShader) glDeleteShader(vertShader);
            if (fragShader) glDeleteShader(fragShader);
            CleanupYuvResources();
            return;
        }

        yuvProgram_ = LinkProgram(vertShader, fragShader);

        glDeleteShader(vertShader);
        glDeleteShader(fragShader);

        if (!yuvProgram_) {
            DLOG("Shader program linking failed\n");
            CleanupYuvResources();
            return;
        }

        locY_ = glGetUniformLocation(yuvProgram_, "uTextureY");
        locU_ = glGetUniformLocation(yuvProgram_, "uTextureU");
        locV_ = glGetUniformLocation(yuvProgram_, "uTextureV");

        DLOG("Shader compiled: program=%u, uniforms Y=%d U=%d V=%d\n",
            yuvProgram_, locY_, locU_, locV_);

        // 创建静态 VBO（全屏四边形）
        static const float quadVertices[] = {
            // Position   TexCoord
            -1.0f, -1.0f,  0.0f, 0.0f,
             1.0f, -1.0f,  1.0f, 0.0f,
             1.0f,  1.0f,  1.0f, 1.0f,
            -1.0f,  1.0f,  0.0f, 1.0f,
        };

        glGenBuffers(1, &yuvVbo_);
        glBindBuffer(GL_ARRAY_BUFFER, yuvVbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quadVertices), quadVertices, GL_STATIC_DRAW);
        glBindBuffer(GL_ARRAY_BUFFER, 0);

        DLOG("Static VBO created: %u\n", yuvVbo_);

        // ────────────────────────────────────────────────────────────────
        // ✅ 优化：给 ImGui 直接绘制用的程序。
        //    顶点数据复用 ImGui 自己的 VBO（ImDrawVert: Position/UV），
        //    投影矩阵在绘制时从 ImGui 后端程序里原样拷贝，
        //    因此画面位置/裁剪与 ImGui::Image 完全一致，
        //    但省掉了「解码帧 → 800x600 RGB 纹理 → 再采样一次」的整遍 FBO 合成。
        // ────────────────────────────────────────────────────────────────
        const char* imguiVertSrc = R"(
        #version 100
        attribute vec2 Position;
        attribute vec2 UV;
        uniform mat4 ProjMtx;
        varying vec2 vTexCoord;
        void main() {
            gl_Position = ProjMtx * vec4(Position, 0.0, 1.0);
            vTexCoord = UV;
        })";

        GLuint imguiVert = CompileShader(GL_VERTEX_SHADER, imguiVertSrc);
        GLuint imguiFrag = CompileShader(GL_FRAGMENT_SHADER, fragSrc);

        if (imguiVert && imguiFrag) {
            imguiYuvProgram_ = LinkProgram(imguiVert, imguiFrag);
        } else {
            DLOG("[WARN] ImGui direct YUV shader failed to compile, falling back to FBO path\n");
            if (imguiVert) glDeleteShader(imguiVert);
            if (imguiFrag) glDeleteShader(imguiFrag);
        }
        if (imguiVert) glDeleteShader(imguiVert);
        if (imguiFrag) glDeleteShader(imguiFrag);

        if (imguiYuvProgram_) {
            imguiProjLoc_ = glGetUniformLocation(imguiYuvProgram_, "ProjMtx");
            imguiPosLoc_ = glGetAttribLocation(imguiYuvProgram_, "Position");
            imguiUvLoc_ = glGetAttribLocation(imguiYuvProgram_, "UV");
            imguiLocY_ = glGetUniformLocation(imguiYuvProgram_, "uTextureY");
            imguiLocU_ = glGetUniformLocation(imguiYuvProgram_, "uTextureU");
            imguiLocV_ = glGetUniformLocation(imguiYuvProgram_, "uTextureV");

            // 任何一个位置拿不到都会画错，宁可回退到 FBO 路径
            if (imguiProjLoc_ < 0 || imguiPosLoc_ < 0 || imguiUvLoc_ < 0 ||
                imguiLocY_ < 0 || imguiLocU_ < 0 || imguiLocV_ < 0) {
                DLOG("[WARN] ImGui direct YUV program missing locations (proj=%d pos=%d uv=%d), "
                     "falling back to FBO path\n",
                    imguiProjLoc_, imguiPosLoc_, imguiUvLoc_);
                glDeleteProgram(imguiYuvProgram_);
                imguiYuvProgram_ = 0;
                imguiProjLoc_ = imguiPosLoc_ = imguiUvLoc_ = -1;
                imguiLocY_ = imguiLocU_ = imguiLocV_ = -1;
            } else {
                DLOG("ImGui direct YUV program: %u (proj=%d pos=%d uv=%d)\n",
                    imguiYuvProgram_, imguiProjLoc_, imguiPosLoc_, imguiUvLoc_);
            }
        }

        DLOG("YUV resources initialized successfully\n");
    }

    // ============================================================================
    // YUV 资源清理
    // ============================================================================

    void Player::CleanupYuvResources() {
    for (int i = 0; i < 3; ++i) {
        if (planeY_[i]) { av_free(planeY_[i]); planeY_[i] = nullptr; }
        if (planeU_[i]) { av_free(planeU_[i]); planeU_[i] = nullptr; }
        if (planeV_[i]) { av_free(planeV_[i]); planeV_[i] = nullptr; }
    }
    
    for (int i = 0; i < kYuvTexSets; ++i) {
        if (texY_[i]) { glDeleteTextures(1, &texY_[i]); texY_[i] = 0; }
        if (texU_[i]) { glDeleteTextures(1, &texU_[i]); texU_[i] = 0; }
        if (texV_[i]) { glDeleteTextures(1, &texV_[i]); texV_[i] = 0; }
    }
    texSet_ = 0;
    
    // ✅ 使用 Mali 函数指针删除 FBO
    if (yuvFbo_ && mali_glDeleteFramebuffers) {
        mali_glDeleteFramebuffers(1, &yuvFbo_);
        yuvFbo_ = 0;
    }
    
    if (yuvProgram_) { glDeleteProgram(yuvProgram_); yuvProgram_ = 0; }
    if (yuvVbo_) { glDeleteBuffers(1, &yuvVbo_); yuvVbo_ = 0; }

    if (imguiYuvProgram_) { glDeleteProgram(imguiYuvProgram_); imguiYuvProgram_ = 0; }
    imguiProjLoc_ = imguiPosLoc_ = imguiUvLoc_ = -1;
    imguiLocY_ = imguiLocU_ = imguiLocV_ = -1;
    
    DLOG("YUV resources cleaned up\n");
}

    // ============================================================================
    // YUV → RGB 渲染（FBO 合成）
    // ============================================================================

    void Player::RenderYuvToRgbTexture() {
    GLint prevFbo, prevProgram, prevVbo, prevActiveTexture;
    GLint prevViewport[4];
    GLint prevTexture0, prevTexture1, prevTexture2;
    
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    glGetIntegerv(GL_CURRENT_PROGRAM, &prevProgram);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prevVbo);
    glGetIntegerv(GL_VIEWPORT, prevViewport);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prevActiveTexture);
    
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexture0);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexture1);
    glActiveTexture(GL_TEXTURE2);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prevTexture2);
    
    // ✅ 使用 Mali 函数指针绑定 FBO
    mali_glBindFramebuffer(GL_FRAMEBUFFER, yuvFbo_);
    glViewport(0, 0, width_, height_);
    glUseProgram(yuvProgram_);
    
    glUniform1i(locY_, 0);
    glUniform1i(locU_, 1);
    glUniform1i(locV_, 2);
    
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, texY_[texSet_]);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, texU_[texSet_]);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, texV_[texSet_]);
    
    glBindBuffer(GL_ARRAY_BUFFER, yuvVbo_);
    
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4*sizeof(float), (void*)0);
    
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4*sizeof(float), (void*)(2*sizeof(float)));
    
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    
    // 恢复状态
    glUseProgram(prevProgram);
    // ✅ 使用 Mali 函数指针恢复 FBO
    mali_glBindFramebuffer(GL_FRAMEBUFFER, prevFbo);
    glBindBuffer(GL_ARRAY_BUFFER, prevVbo);
    glViewport(prevViewport[0], prevViewport[1], prevViewport[2], prevViewport[3]);
    
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, prevTexture0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, prevTexture1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, prevTexture2);
    
    glActiveTexture(prevActiveTexture);
}

    // ============================================================================
    // [修改2] Player::Load — 插入 forceSwsScale_ 拦截 + 修正 YUV 分辨率
    // ============================================================================

    bool Player::Load(const std::string& path) {
        Unload();

        DLOG("========== Loading Video ==========\n");
        DLOG("Path: %s\n", path.c_str());

        // ✅ OpenGL 环境诊断
        const GLubyte* version = glGetString(GL_VERSION);
        const GLubyte* vendor = glGetString(GL_VENDOR);
        const GLubyte* renderer = glGetString(GL_RENDERER);

        DLOG("OpenGL Version: %s\n", version ? (const char*)version : "NULL");
        DLOG("OpenGL Vendor: %s\n", vendor ? (const char*)vendor : "NULL");
        DLOG("OpenGL Renderer: %s\n", renderer ? (const char*)renderer : "NULL");

        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            DLOG("File not found\n");
            return false;
        }
        fclose(f);

        // 增加分析参数（解决 MKV 警告）
        decoder_.formatCtx = avformat_alloc_context();
        decoder_.formatCtx->probesize = 10 * 1024 * 1024;  // 10MB
        decoder_.formatCtx->max_analyze_duration = 10 * AV_TIME_BASE;  // 10秒

        if (avformat_open_input(&decoder_.formatCtx, path.c_str(), nullptr, nullptr) != 0) {
            DLOG("avformat_open_input failed\n");
            return false;
        }

        if (avformat_find_stream_info(decoder_.formatCtx, nullptr) < 0) {
            DLOG("avformat_find_stream_info failed\n");
            CleanupFFmpeg();
            return false;
        }

        for (unsigned i = 0; i < decoder_.formatCtx->nb_streams; i++) {
            AVCodecParameters* codecpar = decoder_.formatCtx->streams[i]->codecpar;

            if (codecpar->codec_type == AVMEDIA_TYPE_VIDEO && decoder_.videoStreamIndex == -1) {
                decoder_.videoStreamIndex = i;

                const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
                if (!codec) {
                    DLOG("Video decoder not found\n");
                    CleanupFFmpeg();
                    return false;
                }

                decoder_.videoCodecCtx = avcodec_alloc_context3(codec);
                avcodec_parameters_to_context(decoder_.videoCodecCtx, codecpar);

                // 解码器优化参数（ARMv7双核 + NEON）
                AVDictionary* opts = nullptr;
                av_dict_set(&opts, "threads", "2", 0);
                av_dict_set(&opts, "refcounted_frames", "1", 0);
                av_dict_set(&opts, "flags2", "+fast", 0);

                // H.264特定优化（如果是其他编码格式会被忽略）
                if (codecpar->codec_id == AV_CODEC_ID_H264) {
                    av_dict_set(&opts, "skip_loop_filter", "all", 0);
                }

                if (avcodec_open2(decoder_.videoCodecCtx, codec, &opts) < 0) {
                    DLOG("avcodec_open2 (video) failed\n");
                    av_dict_free(&opts);
                    CleanupFFmpeg();
                    return false;
                }
                av_dict_free(&opts);

                // 保存原始尺寸
                decoder_.originalWidth = decoder_.videoCodecCtx->width;
                decoder_.originalHeight = decoder_.videoCodecCtx->height;

                videoInfo_.width = decoder_.originalWidth;
                videoInfo_.height = decoder_.originalHeight;
                videoInfo_.codecName = codec->name;
                videoInfo_.bitrate = codecpar->bit_rate;

                AVStream* stream = decoder_.formatCtx->streams[i];
                if (stream->avg_frame_rate.den != 0 && stream->avg_frame_rate.num != 0) {
                    fps_ = av_q2d(stream->avg_frame_rate);
                }
                else {
                    fps_ = Config::DEFAULT_FPS;
                }
                videoInfo_.fps = fps_;

                decoder_.timeBase = av_q2d(stream->time_base);

                if (decoder_.formatCtx->duration != AV_NOPTS_VALUE) {
                    videoInfo_.duration = decoder_.formatCtx->duration / AV_TIME_BASE;
                }

            }
            else if (codecpar->codec_type == AVMEDIA_TYPE_AUDIO && decoder_.audioStreamIndex == -1) {
                decoder_.audioStreamIndex = i;
                hasAudio_ = true;

                const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
                if (codec) {
                    audioInfo_.codecName = codec->name;
                    audioInfo_.sampleRate = codecpar->sample_rate;

#if LIBAVCODEC_VERSION_MAJOR < 59
                    audioInfo_.channels = codecpar->channels;
#else
                    audioInfo_.channels = codecpar->ch_layout.nb_channels;
#endif
                    audioInfo_.bitrate = codecpar->bit_rate;
                }
            }
        }

        if (decoder_.videoStreamIndex == -1) {
            DLOG("No video stream\n");
            CleanupFFmpeg();
            return false;
        }

        decoder_.frame = av_frame_alloc();
        decoder_.packet = av_packet_alloc();

        if (!decoder_.frame || !decoder_.packet) {
            DLOG("Frame allocation failed\n");
            CleanupFFmpeg();
            return false;
        }

        // ✅ 优先级2：分辨率预缩放（保持宽高比，适应800x600）
        CalculateRenderDimensions();

        DLOG("Original video size: %dx%d\n", decoder_.originalWidth, decoder_.originalHeight);
        DLOG("Render size: %dx%d\n", width_, height_);

        // 清除遗留错误
        while (glGetError() != GL_NO_ERROR);

        // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    // ✅ 终极 FBO 激活逻辑：针对 Mali_linux.so 的动态提取
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    bool hasFbo = false;
 
    if (forceSwsScale_) {
        // ✅ 修复1：Checkbox 勾选时直接强制关闭 FBO，进入 sws_scale 路径
        DLOG("Manual override: forceSwsScale is TRUE. Forcing CPU sws_scale path.\n");
        hasFbo = false;
    } else {
    #ifdef DESKTOP
        hasFbo = true;
        DLOG("Desktop OpenGL detected, FBO enabled by default\n");
    #else
        // 使用 dlsym 强行从当前进程的内存中提取 Mali 符号
        // 优先找标准名，找不到再找 OES 后缀名
        DLOG("Attempting to extract Mali FBO symbols via dlsym...\n");
        
        mali_glGenFramebuffers = (PFN_GENFRAMEBUFFERS)dlsym(RTLD_DEFAULT, "glGenFramebuffers");
        if (!mali_glGenFramebuffers) {
            mali_glGenFramebuffers = (PFN_GENFRAMEBUFFERS)dlsym(RTLD_DEFAULT, "glGenFramebuffersOES");
            if (mali_glGenFramebuffers) DLOG("  glGenFramebuffers: found via OES suffix\n");
        } else {
            DLOG("  glGenFramebuffers: found (standard)\n");
        }
 
        mali_glBindFramebuffer = (PFN_BINDFRAMEBUFFER)dlsym(RTLD_DEFAULT, "glBindFramebuffer");
        if (!mali_glBindFramebuffer) {
            mali_glBindFramebuffer = (PFN_BINDFRAMEBUFFER)dlsym(RTLD_DEFAULT, "glBindFramebufferOES");
            if (mali_glBindFramebuffer) DLOG("  glBindFramebuffer: found via OES suffix\n");
        } else {
            DLOG("  glBindFramebuffer: found (standard)\n");
        }
 
        mali_glFramebufferTexture2D = (PFN_FRAMEBUFFERTEXTURE2D)dlsym(RTLD_DEFAULT, "glFramebufferTexture2D");
        if (!mali_glFramebufferTexture2D) {
            mali_glFramebufferTexture2D = (PFN_FRAMEBUFFERTEXTURE2D)dlsym(RTLD_DEFAULT, "glFramebufferTexture2DOES");
            if (mali_glFramebufferTexture2D) DLOG("  glFramebufferTexture2D: found via OES suffix\n");
        } else {
            DLOG("  glFramebufferTexture2D: found (standard)\n");
        }
 
        mali_glCheckFramebufferStatus = (PFN_CHECKFRAMEBUFFERSTATUS)dlsym(RTLD_DEFAULT, "glCheckFramebufferStatus");
        if (!mali_glCheckFramebufferStatus) {
            mali_glCheckFramebufferStatus = (PFN_CHECKFRAMEBUFFERSTATUS)dlsym(RTLD_DEFAULT, "glCheckFramebufferStatusOES");
            if (mali_glCheckFramebufferStatus) DLOG("  glCheckFramebufferStatus: found via OES suffix\n");
        } else {
            DLOG("  glCheckFramebufferStatus: found (standard)\n");
        }
 
        mali_glDeleteFramebuffers = (PFN_DELETEFRAMEBUFFERS)dlsym(RTLD_DEFAULT, "glDeleteFramebuffers");
        if (!mali_glDeleteFramebuffers) {
            mali_glDeleteFramebuffers = (PFN_DELETEFRAMEBUFFERS)dlsym(RTLD_DEFAULT, "glDeleteFramebuffersOES");
            if (mali_glDeleteFramebuffers) DLOG("  glDeleteFramebuffers: found via OES suffix\n");
        } else {
            DLOG("  glDeleteFramebuffers: found (standard)\n");
        }
 
        // 验证我们是否成功集齐了所有的 FBO 龙珠
        if (mali_glGenFramebuffers && mali_glBindFramebuffer && 
            mali_glFramebufferTexture2D && mali_glCheckFramebufferStatus && mali_glDeleteFramebuffers) {
            
            DLOG("All Mali FBO symbols extracted, testing creation...\n");
            
            GLuint testFbo = 0;
            mali_glGenFramebuffers(1, &testFbo);
            GLenum err = glGetError();
 
            if (err == GL_NO_ERROR && testFbo != 0) {
                mali_glDeleteFramebuffers(1, &testFbo);
                hasFbo = true;
                DLOG("✓ Mali FBO symbols successfully extracted and verified!\n");
            } else {
                // ✅ 修复内存泄漏：探测失败时 testFbo 也可能已被分配，
                //    原代码只在成功分支删除，失败分支会把这次探测的 FBO 永久留下。
                if (testFbo != 0) {
                    mali_glDeleteFramebuffers(1, &testFbo);
                }
                DLOG("✗ Mali FBO symbol extracted but hardware rejected it (error=0x%x, fbo=%u)\n", err, testFbo);
            }
        } else {
            DLOG("✗ Failed to extract Mali FBO symbols via dlsym:\n");
            DLOG("  GenFramebuffers: %p\n", (void*)mali_glGenFramebuffers);
            DLOG("  BindFramebuffer: %p\n", (void*)mali_glBindFramebuffer);
            DLOG("  FramebufferTexture2D: %p\n", (void*)mali_glFramebufferTexture2D);
            DLOG("  CheckFramebufferStatus: %p\n", (void*)mali_glCheckFramebufferStatus);
            DLOG("  DeleteFramebuffers: %p\n", (void*)mali_glDeleteFramebuffers);
        }
    #endif
    } // end of !forceSwsScale_ block
 
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    // 根据检测结果选择渲染路径
    // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
    
    if (hasFbo) {
        DLOG("✓ Using GPU YUV→RGB shader path\n");
        useYuvShader_ = true;
        
        // 创建最终 RGB 纹理（FBO 附着目标），尺寸为缩放后的目标分辨率
        textureInternalFormat_ = GL_RGB;
        textureFormat_ = GL_RGB;
        textureType_ = GL_UNSIGNED_BYTE;
        bytesPerPixel_ = 3;
        
        glGenTextures(1, &texture_);
        glBindTexture(GL_TEXTURE_2D, texture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, textureInternalFormat_,
                     width_, height_, 0,
                     textureFormat_, textureType_, nullptr);
        
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            DLOG("OpenGL texture creation warning: 0x%x\n", err);
        }
        
        // ✅ 修复2：YUV 资源使用原始视频分辨率，GPU Shader 渲染时自动缩放到 width_×height_
        InitYuvResources(decoder_.originalWidth, decoder_.originalHeight);
        
        // ✅ 检查 YUV 初始化是否成功
        if (!yuvProgram_ || !texY_[0] || !texU_[0] || !texV_[0] || !yuvFbo_) {
            DLOG("[ERROR] YUV resources initialization failed, falling back to sws_scale\n");
            CleanupYuvResources();
            useYuvShader_ = false;
            hasFbo = false;  // 强制进入 sws_scale 分支
        }
    }
    
    if (!hasFbo) {
        DLOG("✗ Using CPU sws_scale path\n");
        useYuvShader_ = false;

        // ✅ 修复内存泄漏：GPU 路径在上面的 hasFbo 分支里已经创建过 texture_
        //    （作为 FBO 的颜色附件）。如果 YUV 初始化失败回退到这里，下面会再
        //    glGenTextures 一次并覆盖 texture_，前一个纹理就再也没人删除。
        //    回退到 CPU 路径前先把它回收，避免每次 Load 泄漏一张 RGB 纹理。
        if (texture_) {
            DLOG("Releasing stale GPU texture %u before CPU fallback\n", texture_);
            glDeleteTextures(1, &texture_);
            texture_ = 0;
        }

        AVPixelFormat swsPixFmt;
        
        // 检查 GL_OES_rgb8_rgba8 扩展
        const char* extensions = (const char*)glGetString(GL_EXTENSIONS);
        if (extensions && strstr(extensions, "GL_OES_rgb8_rgba8")) {
            textureInternalFormat_ = GL_RGB;
            textureFormat_ = GL_RGB;
            textureType_ = GL_UNSIGNED_SHORT_5_6_5;
            bytesPerPixel_ = 2;
            swsPixFmt = AV_PIX_FMT_RGB565LE;
            DLOG("Using RGB565 texture format (50%% bandwidth reduction)\n");
        }
        else {
            textureInternalFormat_ = GL_RGB;
            textureFormat_ = GL_RGB;
            textureType_ = GL_UNSIGNED_BYTE;
            bytesPerPixel_ = 3;
            swsPixFmt = AV_PIX_FMT_RGB24;
            DLOG("Using RGB24 texture format\n");
        }
 
        int bufferSize = width_ * height_ * bytesPerPixel_;
        DLOG("Allocating 3 frame buffers, %d bytes each (total: %.2f MB)\n",
            bufferSize, (bufferSize * 3) / 1024.0 / 1024.0);
 
        frameBuffer_[0] = (uint8_t*)av_malloc(bufferSize);
        frameBuffer_[1] = (uint8_t*)av_malloc(bufferSize);
        frameBuffer_[2] = (uint8_t*)av_malloc(bufferSize);
 
        if (!frameBuffer_[0] || !frameBuffer_[1] || !frameBuffer_[2]) {
            DLOG("Buffer allocation failed: [0]=%p [1]=%p [2]=%p\n",
                (void*)frameBuffer_[0], (void*)frameBuffer_[1], (void*)frameBuffer_[2]);
 
            for (int i = 0; i < 3; i++) {
                if (frameBuffer_[i]) {
                    av_free(frameBuffer_[i]);
                    frameBuffer_[i] = nullptr;
                }
            }
            CleanupFFmpeg();
            return false;
        }
 
        DLOG("Buffers allocated: [0]=%p [1]=%p [2]=%p\n",
            (void*)frameBuffer_[0], (void*)frameBuffer_[1], (void*)frameBuffer_[2]);
 
        // 初始化 sws_scale
        decoder_.swsCtx = sws_getContext(
            decoder_.originalWidth, decoder_.originalHeight, decoder_.videoCodecCtx->pix_fmt,
            width_, height_, swsPixFmt,
            SWS_FAST_BILINEAR,
            nullptr, nullptr, nullptr
        );
 
        if (!decoder_.swsCtx) {
            DLOG("sws_getContext failed\n");
            for (int i = 0; i < 3; i++) {
                if (frameBuffer_[i]) {
                    av_free(frameBuffer_[i]);
                    frameBuffer_[i] = nullptr;
                }
            }
            CleanupFFmpeg();
            return false;
        }
 
        glGenTextures(1, &texture_);
        glBindTexture(GL_TEXTURE_2D, texture_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
 
        glTexImage2D(GL_TEXTURE_2D, 0, textureInternalFormat_,
            width_, height_, 0,
            textureFormat_, textureType_, nullptr);
 
        GLenum err = glGetError();
        if (err != GL_NO_ERROR) {
            DLOG("OpenGL texture creation warning: 0x%x (continuing anyway)\n", err);
        }
    }

        // 初始化三重缓冲状态
        writingBuffer_.store(0, std::memory_order_relaxed);
        readyBuffer_.store(-1, std::memory_order_relaxed);
        displayingBuffer_.store(1, std::memory_order_relaxed);

        currentVideoPath_ = path;
        isLoaded_ = true;
        ResetCounters();

        DLOG("Video loaded: %dx%d @ %.2f FPS (%s mode)\n",
            width_, height_, fps_, useYuvShader_ ? "YUV Shader" : "sws_scale");
        DLOG("Texture format: internal=0x%x format=0x%x type=0x%x bpp=%d\n",
            textureInternalFormat_, textureFormat_, textureType_, bytesPerPixel_);
        DLOG("Has audio: %s\n", hasAudio_ ? "YES" : "NO");
        if (videoInfo_.duration > 0) {
            DLOG("Duration: %.2f seconds\n", (double)decoder_.formatCtx->duration / AV_TIME_BASE);
        }
        DLOG("Triple buffering initialized: W=0, R=-1, D=1\n");
        DLOG("========================================\n");

        return true;
    }

    // ============================================================================
// Unload
    // ============================================================================

    void Player::Unload() {
        // 先停止渲染线程
        if (isPlaying_) {
            Pause();  // Pause() 会等待 renderThread_.join()
        }

        // 确保渲染线程已完全停止
        if (renderThread_.joinable()) {
            DLOG("[UNLOAD] Waiting for render thread to finish...\n");
            renderThread_.join();
        }

        CleanupFFmpeg();

        // 清理缓冲区：两套缓冲都无条件清理（对 nullptr 安全），不再依赖
        // useYuvShader_ 标志，避免标志与实际分配不一致时残留一块内存。
        CleanupYuvResources();
        for (int i = 0; i < 3; i++) {
            if (frameBuffer_[i]) {
                av_free(frameBuffer_[i]);
                frameBuffer_[i] = nullptr;
            }
        }
        useYuvShader_ = false;

        // 重置缓冲区状态，防止后续 UpdateTexture() 访问无效指针
        readyBuffer_.store(-1, std::memory_order_release);
        writingBuffer_.store(0, std::memory_order_release);
        displayingBuffer_.store(1, std::memory_order_release);

        if (texture_) {
            glDeleteTextures(1, &texture_);
            texture_ = 0;
        }

        isLoaded_ = false;
        currentPtsMs_.store(-1, std::memory_order_relaxed);
        currentVideoPath_ = "";
        width_ = 0;
        height_ = 0;
        fps_ = 0.0;
        hasAudio_ = false;

        videoInfo_ = VideoInfo{};
        audioInfo_ = AudioInfo{};

        DLOG("Video unloaded\n");
    }

    // ============================================================================
    // 播放控制
    // ============================================================================

    void Player::Play() {
        if (!isLoaded_ || isPlaying_) {
            return;
        }

        // 确保上次的渲染线程已完全停止
        if (renderThread_.joinable()) {
            DLOG("[WARN] Previous render thread still running, waiting...\n");
            shouldStop_ = true;
            renderThread_.join();
        }

        isPlaying_ = true;
        shouldStop_.store(false, std::memory_order_release);  // ✅ 关键：重置停止标志
        fpsCalcStartTime_ = std::chrono::steady_clock::now();
        fpsFrameCount_ = 0;

        // 根据暂停位置或音频位置校准时钟
        if (connector_ && controlAudio_) {
            // 如果启用音频控制，从当前音频位置开始
            int currentAudioPos = GetAudioPositionS();
            playStartTime_ = std::chrono::steady_clock::now()
                - std::chrono::milliseconds(currentAudioPos * 1000);
            DLOG("Play started with audio control, synced to audioPos=%ds\n", currentAudioPos);
        }
        else {
            // ✅ 从暂停位置恢复（或从头开始）
            playStartTime_ = std::chrono::steady_clock::now()
                - std::chrono::milliseconds(pausedPositionMs_);
            DLOG("Play started from position %dms\n", pausedPositionMs_);
        }

        if (connector_ && controlAudio_) {
            if (connector_->status.State == PlayStateE::PLAYING) {
                Connector::SetPosition(connector_, 0);
            }
            Connector::Play(connector_, nullptr);
            DLOG("Audio started via Connector\n");
        }

        renderThread_ = std::thread(&Player::RenderLoop, this);
        DLOG("Video playing\n");
    }

    void Player::Pause() {
        if (!isPlaying_) {
            return;
        }

        // ✅ 保存当前播放位置（在停止线程之前）
        pausedPositionMs_ = GetExpectedVideoMs();
        DLOG("Pausing at position %dms\n", pausedPositionMs_);

        shouldStop_ = true;
        if (renderThread_.joinable()) {
            renderThread_.join();
        }

        isPlaying_ = false;

        if (connector_ && controlAudio_) {
            if (connector_->status.State == PlayStateE::PLAYING) {
                Connector::Pause(connector_, nullptr);
                DLOG("Audio paused via Connector\n");
            }
        }

        DLOG("Video paused at %dms\n", pausedPositionMs_);
    }

    void Player::Stop() {
        if (!isLoaded_) {
            return;
        }

        if (isPlaying_) {
            Pause();
        }

        // 重置暂停位置
        pausedPositionMs_ = 0;

        if (connector_ && controlAudio_) {
            Connector::Pause(connector_, nullptr);
            DLOG("Audio reset via Connector\n");
        }

        Unload();
        DLOG("Video stopped and unloaded\n");
    }

    // ============================================================================
    // 配置
    // ============================================================================

    void Player::SetDisableFrameDelay(bool disable) {
        disableFrameDelay_ = disable;
        if (disable) {
            enableFrameskip_ = false;
        }
    }

    // ============================================================================
    // [修改3] Player::UpdateTexture — Y 平面上传使用原始分辨率
    // ============================================================================

    void Player::UpdateTexture() {
        if (!isLoaded_)return;//|| !videoVisible_) return;

        std::lock_guard<std::mutex> lock(swapMutex_);

        // ✅ 检查是否有ready帧
        int ready = readyBuffer_.load(std::memory_order_acquire);
        if (ready < 0 || ready >= 3) {
            return;
        }

        if (useYuvShader_) {
            auto uploadStart = std::chrono::steady_clock::now();

            // 检查 YUV 缓冲区指针
            if (!planeY_[ready] || !planeU_[ready] || !planeV_[ready]) {
                DLOG("[ERROR] UpdateTexture: YUV buffer %d is null\n", ready);
                readyBuffer_.store(-1, std::memory_order_release);
                return;
            }

            // ✅ 纹理轮换：这一帧写进「上一帧绘制没用过」的下一组。
            //    直接写回同一组时，驱动会在 glTexSubImage2D 里等上一帧的
            //    GPU 采样结束（隐式同步），实测把 UI 卡在 40fps。
            const int uploadSet = (texSet_ + 1) % kYuvTexSets;

            // 上传 Y/U/V 到三个纹理
#ifdef DESKTOP
            GLenum format = GL_RED;
#else
            GLenum format = GL_LUMINANCE;
#endif

// ✅ 修复3：Y 平面上传使用原始分辨率（纹理本身就是按原始尺寸分配的）
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, texY_[uploadSet]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
            decoder_.originalWidth, decoder_.originalHeight,
                format, GL_UNSIGNED_BYTE, planeY_[ready]);

// U/V 平面的 uvWidth_/uvHeight_ 在 InitYuvResources 中已经是原始尺寸的一半，保持不变
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, texU_[uploadSet]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uvWidth_, uvHeight_,
                format, GL_UNSIGNED_BYTE, planeU_[ready]);

            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D, texV_[uploadSet]);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uvWidth_, uvHeight_,
                format, GL_UNSIGNED_BYTE, planeV_[ready]);

            // 之后本帧的绘制（ImGui 的 draw callback）用这一组
            texSet_ = uploadSet;

            // ✅ 性能：glGetError 会打断驱动的命令流，只在调试开关下检查
            if (showDebugInfo_) {
                GLenum err = glGetError();
                if (err != GL_NO_ERROR) {
                    DLOG("[ERROR] glTexSubImage2D (YUV) failed: 0x%x\n", err);
                }
            }

            // ✅ 优化：能直接给 ImGui 画时，不再做 FBO 合成；
            //    只有着色器创建失败才回退到原来的 FBO 路径
            if (!UseDirectYuvDraw()) {
                RenderYuvToRgbTexture();
            }

            lastUploadMs_ = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - uploadStart).count();
        }
        else {
            auto uploadStart = std::chrono::steady_clock::now();

            // 原有 RGB 路径
            if (!frameBuffer_[ready]) {
                DLOG("[ERROR] UpdateTexture: ready buffer %d is null\n", ready);
                readyBuffer_.store(-1, std::memory_order_release);
                return;
            }

            // 检查纹理是否有效
            if (texture_ == 0) {
                DLOG("[ERROR] UpdateTexture: texture is 0\n");
                return;
            }

            glBindTexture(GL_TEXTURE_2D, texture_);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                width_, height_,
                textureFormat_, textureType_,
                frameBuffer_[ready]);

            if (showDebugInfo_) {
                GLenum err = glGetError();
                if (err != GL_NO_ERROR) {
                    DLOG("[ERROR] glTexSubImage2D failed: 0x%x\n", err);
                }
            }

            lastUploadMs_ = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - uploadStart).count();
        }

        // 交换缓冲区
        int oldDisplaying = displayingBuffer_.exchange(ready, std::memory_order_acq_rel);
        readyBuffer_.store(-1, std::memory_order_release);
    }

    // ============================================================================
    // 统计信息
    // ============================================================================

    int Player::GetActualVideoPtsMs() const {
        if (!isLoaded_) {
            return -1;
        }
        // 只读解码线程发布出来的快照，不去碰 decoder_.frame（跨线程读会有竞态）
        return currentPtsMs_.load(std::memory_order_relaxed);
    }

    void Player::UpdateCurrentPtsFromFrame() {
        if (!decoder_.frame || decoder_.frame->pts == AV_NOPTS_VALUE) {
            currentPtsMs_.store(-1, std::memory_order_relaxed);
            return;
        }
        double positionSec = decoder_.frame->pts * decoder_.timeBase;
        currentPtsMs_.store((int)(positionSec * 1000.0), std::memory_order_relaxed);
    }

    int Player::GetExpectedVideoMs() const {
        // ✅ 始终基于系统时钟计算连续的期望位置
        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - playStartTime_
        ).count();
        return (int)elapsed;
    }

    int Player::GetVideoPositionMs() const {
        // videoPos = 实际 PTS
        return GetActualVideoPtsMs();
    }

    int Player::GetAudioPositionS() const {
        if (connector_) {
            return connector_->status.Elapsed;
        }
        return 0;
    }

    int Player::GetDiffMs() const {
        // ✅ 纯粹的位置差：diff = videoPos - expectedVideoPos
        // diffOffsetMs_ 只在判断是否需要跳转时使用
        int videoPos = GetActualVideoPtsMs();
        if (videoPos < 0) return 0;

        int expectedPos = GetExpectedVideoMs();
        return videoPos - expectedPos;
    }

    int Player::GetDisplayDiffMs() const {
        int diff = GetDiffMs();
        if (steadyDiffValid_) {
            return diff - steadyDiffMs_;
        }
        return diff;
    }

    double Player::GetCurrentFPS() const {
        return currentFPS_;
    }

    // ============================================================================
    // 尺寸计算
    // ============================================================================

    void Player::CalculateRenderDimensions() {
        int originalWidth = decoder_.originalWidth;
        int originalHeight = decoder_.originalHeight;

        // 如果原始尺寸小于等于800x600，不缩放
        if (originalWidth <= Config::MAX_RENDER_WIDTH &&
            originalHeight <= Config::MAX_RENDER_HEIGHT) {
            width_ = originalWidth;
            height_ = originalHeight;
            videoInfo_.renderWidth = width_;
            videoInfo_.renderHeight = height_;
            return;
        }

        // 计算缩放比例（保持宽高比，适应800x600）
        float scaleX = (float)Config::MAX_RENDER_WIDTH / originalWidth;
        float scaleY = (float)Config::MAX_RENDER_HEIGHT / originalHeight;
        float scale = std::min(scaleX, scaleY);

        // 缩放并确保尺寸为偶数（某些编解码器要求）
        width_ = ((int)(originalWidth * scale)) & ~1;
        height_ = ((int)(originalHeight * scale)) & ~1;

        videoInfo_.renderWidth = width_;
        videoInfo_.renderHeight = height_;
    }

    // ============================================================================
    // 自动 Decode-Only 状态更新
    // ============================================================================

    void Player::UpdateAutoDecodeOnlyState() {
        // if (!videoVisible_) {
        //     if (inAutoDecodeOnlyMode_) {
        //         inAutoDecodeOnlyMode_ = false;
        //         DLOG("[AUTO-DECODE-ONLY] Exiting mode: video not visible\n");
        //     }
        //     return;
        // }

        if (!enableAutoDecodeOnly_ || !enableFrameskip_) {
            if (inAutoDecodeOnlyMode_) {
                inAutoDecodeOnlyMode_ = false;
                DLOG("[AUTO-DECODE-ONLY] Feature disabled, exiting mode\n");
            }
            return;
        }

        int diffMs = GetDiffMs();

        if (!inAutoDecodeOnlyMode_) {
            if (diffMs <= Config::DECODE_ONLY_THRESHOLD_MS) {
                inAutoDecodeOnlyMode_ = true;
                DLOG("[AUTO-DECODE-ONLY] Entering mode: diff=%dms (threshold=%dms)\n",
                    diffMs, Config::DECODE_ONLY_THRESHOLD_MS);
                DLOG("[AUTO-DECODE-ONLY] Skipping texture upload & rendering to catch up\n");
            }
        }
        else {
            if (diffMs >= Config::DECODE_ONLY_RECOVER_MS) {
                inAutoDecodeOnlyMode_ = false;
                DLOG("[AUTO-DECODE-ONLY] Exiting mode: diff=%dms (recover threshold=%dms)\n",
                    diffMs, Config::DECODE_ONLY_RECOVER_MS);
                DLOG("[AUTO-DECODE-ONLY] Resuming normal rendering\n");
            }
        }
    }

    // ============================================================================
    // 渲染循环
    // ============================================================================

    void Player::RenderLoop() {
        try {
            DLOG("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
            DLOG("Render loop started (%s)\n", useYuvShader_ ? "YUV Shader" : "sws_scale");
            DLOG("Video: %dx%d @ %.2f fps\n", width_, height_, fps_);
            DLOG("Audio control: %s\n", controlAudio_ ? "ENABLED" : "DISABLED");
            DLOG("Frameskip: %s\n", enableFrameskip_ ? "ENABLED" : "DISABLED");
            DLOG("Auto Decode-Only: %s\n", enableAutoDecodeOnly_ ? "ENABLED" : "DISABLED");
            DLOG("Diff offset (tolerance): %dms\n", diffOffsetMs_);
            DLOG("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");

            int logCounter = 0;

            int lastAudioPosForClock = -1;  // 用于检测音频位置变化

            // ✅ 帧节奏：按「上一帧目标时间 + 1/fps」推进，
            //    而不是「解码完再 sleep(1/fps)」——后者会把解码耗时也叠加进周期，
            //    导致实际产出低于源帧率，然后靠「追赶模式」突发补帧，UI 来不及取就丢帧。
            auto nextFrameDue = std::chrono::steady_clock::now();

            while (!shouldStop_.load(std::memory_order_acquire)) {

                // 步骤 1：校准期望时钟
                if (connector_ && controlAudio_) {
                    int currentAudioPos = GetAudioPositionS();

                    // 当 audioPos 更新时，校准 playStartTime_ 基准
                    // 这样 GetExpectedVideoMs() 返回的值会以 audioPos 为基准连续增长
                    if (currentAudioPos != lastAudioPosForClock) {
                        // ✅ 关键修复：校准基准，使 expectedPos 对齐到 audioPos
                        playStartTime_ = std::chrono::steady_clock::now()
                            - std::chrono::milliseconds(currentAudioPos * 1000);
                        lastAudioPosForClock = currentAudioPos;

                        // ✅ 音频时钟只有整秒精度，而且这个值到达的时刻带一个固定相位，
                        //    于是 expectedPos 会长期比真实音频位置慢一个固定量，
                        //    diff 就会长期偏正（实测 +500~800ms，但实际音画是同步的）。
                        //    这里用每次秒跳变时的 diff 做慢速平均，把这段稳态偏差分离出来
                        //    —— 只用于显示，不参与 seek / 追赶判断。
                        int freshDiff = GetDiffMs();
                        if (!steadyDiffValid_) {
                            steadyDiffMs_ = freshDiff;
                            steadyDiffValid_ = true;
                        } else {
                            steadyDiffMs_ += (freshDiff - steadyDiffMs_) / 8;
                        }

                        if (showDebugInfo_) {
                            DLOG("[CLOCK] audioPos updated: %ds, recalibrated playStartTime_ "
                                 "(diff=%+dms, steady=%+dms)\n",
                                currentAudioPos, freshDiff, steadyDiffMs_);
                        }
                    }
                }

                // 步骤 2：解码下一帧
                if (!DecodeNextFrame()) {
                    DLOG("[PLAYBACK] EOF reached or decode error, stopping\n");
                    shouldStop_.store(true, std::memory_order_release);
                    break;
                }

                if (!decoder_.frame) {
                    DLOG("[ERROR] decoder_.frame is null after decode\n");
                    shouldStop_.store(true, std::memory_order_release);
                    break;
                }

                // ✅ 如果是仅解码模式，跳过 sws_scale 和缓冲区交换
                if (decodeOnly_) {
                    displayedFrames_++;
                    fpsFrameCount_++;
                    continue;
                }

                // // 如果不可见，跳过拷贝和渲染
                // if (!videoVisible_) {
                //     displayedFrames_++;
                //     fpsFrameCount_++;
                //     continue;
                // }

                // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
                // 步骤 3：获取 videoPos（实际 PTS）
                // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
                int videoPos = GetActualVideoPtsMs();

                // 获取 PTS 前检查 frame 的 pts 有效性（av_frame_get_best_effort_timestamp 可能更好）
                if (decoder_.frame->pts == AV_NOPTS_VALUE) {
                    if (showDebugInfo_) {
                        DLOG("[FRAME] Skipping frame with no PTS\n");
                    }
                    continue;
                }

                // 步骤 4：同步检查
                if (enableFrameskip_ && connector_) {
                    HandleSync();
                }
                // ✅ 步骤 4.5：更新自动 Decode-Only 状态（仅在可见时启用）
                //if (videoVisible_) {  // ✅ 新增：仅在可见时检查 auto decode-only
                UpdateAutoDecodeOnlyState();
                // }
                // else {
                //     // ✅ 不可见时强制退出 auto decode-only 模式
                //     if (inAutoDecodeOnlyMode_) {
                //         inAutoDecodeOnlyMode_ = false;
                //         DLOG("[AUTO-DECODE-ONLY] Exiting mode: video not visible\n");
                //     }
                // }

                // 如果处于自动 Decode-Only 模式，跳过拷贝和渲染
                if (inAutoDecodeOnlyMode_) {
                    displayedFrames_++;
                    fpsFrameCount_++;

                    if (showDebugInfo_ && logCounter % 30 == 0) {
                        DLOG("[AUTO-DECODE-ONLY] Active: diff=%dms, skipping render\n", GetDiffMs());
                    }

                    logCounter++;
                    continue;
                }

                int writing = writingBuffer_.load(std::memory_order_acquire);
                if (writing < 0 || writing >= 3) {
                    DLOG("[ERROR] Invalid writing index: %d, resetting to 0\n", writing);
                    writingBuffer_.store(0, std::memory_order_release);
                    continue;
                }

                // 步骤 5：根据模式拷贝数据
                if (useYuvShader_) {
                    // YUV 模式：直接拷贝 Y/U/V 平面
                    if (!planeY_[writing] || !planeU_[writing] || !planeV_[writing]) {
                        DLOG("[ERROR] Null YUV buffer at index %d\n", writing);
                        shouldStop_.store(true, std::memory_order_release);
                        break;
                    }

                    AVFrame* f = decoder_.frame;

                    // ✅ 修复4：拷贝 Y 平面时使用原始视频分辨率（否则只会拷贝左上角裁切部分）
                    for (int row = 0; row < decoder_.originalHeight; ++row) {
                        memcpy(planeY_[writing] + row * yStride_,
                            f->data[0] + row * f->linesize[0],
                            decoder_.originalWidth);
                    }

                    // U/V 平面的 uvHeight_/uvWidth_ 已在 InitYuvResources 中修正为原始尺寸的一半，保持不变
                    for (int row = 0; row < uvHeight_; ++row) {
                        memcpy(planeU_[writing] + row * uStride_,
                            f->data[1] + row * f->linesize[1],
                            uvWidth_);
                    }

                    // 拷贝 V 平面
                    for (int row = 0; row < uvHeight_; ++row) {
                        memcpy(planeV_[writing] + row * vStride_,
                            f->data[2] + row * f->linesize[2],
                            uvWidth_);
                    }

                }
                else {
                    // RGB 模式：使用 sws_scale
                    if (!frameBuffer_[writing]) {
                        DLOG("[ERROR] Null writing buffer at index %d\n", writing);
                        shouldStop_.store(true, std::memory_order_release);
                        break;
                    }

                    if (!decoder_.swsCtx) {
                        DLOG("[ERROR] swsCtx is null, cannot scale frame\n");
                        shouldStop_.store(true, std::memory_order_release);
                        break;
                    }

                    uint8_t* dest[4] = { frameBuffer_[writing], nullptr, nullptr, nullptr };
                    int destLinesize[4] = { width_ * bytesPerPixel_, 0, 0, 0 };

                    int swsResult = sws_scale(
                        decoder_.swsCtx,
                        (const uint8_t* const*)decoder_.frame->data,
                        decoder_.frame->linesize,
                        0,
                        decoder_.originalHeight,
                        dest,
                        destLinesize
                    );

                    if (swsResult < 0) {
                        DLOG("[ERROR] sws_scale failed: %d\n", swsResult);
                        continue;
                    }
                }

                // 步骤 6：缓冲区交换
                {
                    std::lock_guard<std::mutex> lock(swapMutex_);

                    int displaying = displayingBuffer_.load(std::memory_order_acquire);
                    int oldReady = readyBuffer_.load(std::memory_order_acquire);

                    readyBuffer_.store(writing, std::memory_order_release);

                    int nextWriting = -1;
                    if (oldReady >= 0 && oldReady != displaying) {
                        nextWriting = oldReady;
                        skippedFrames_++;
                    }
                    else {
                        for (int i = 0; i < 3; i++) {
                            if (i != writing && i != displaying) {
                                nextWriting = i;
                                break;
                            }
                        }
                    }

                    if (nextWriting < 0 || nextWriting >= 3) {
                        DLOG("[ERROR] Failed to find next writing buffer\n");
                        nextWriting = (writing + 1) % 3;
                    }

                    writingBuffer_.store(nextWriting, std::memory_order_release);

                    if (showDebugInfo_ && logCounter % 10 == 0) {
                        DLOG("[BUFFER] W:%d → R:%d, next W:%d (D:%d) %s\n",
                            writing, writing, nextWriting, displaying,
                            (oldReady >= 0) ? "[DROPPED]" : "");
                    }
                }

                displayedFrames_++;

                // 步骤 7：计算实时帧率
                fpsFrameCount_++;
                auto now = std::chrono::steady_clock::now();
                auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                    now - fpsCalcStartTime_
                ).count();

                if (elapsed >= 1000) {
                    currentFPS_ = fpsFrameCount_ * 1000.0 / elapsed;
                    fpsFrameCount_ = 0;
                    fpsCalcStartTime_ = now;
                }

                // 步骤 8：帧率控制（绝对时间轴，避免累积漂移）
                bool shouldDelay = GetShouldDelay();

                if (shouldDelay && fps_ > 0.0) {
                    const auto frameInterval = std::chrono::microseconds(
                        (long long)(1000000.0 / fps_ + 0.5));
                    nextFrameDue += frameInterval;

                    auto nowDue = std::chrono::steady_clock::now();
                    if (nextFrameDue > nowDue) {
                        std::this_thread::sleep_until(nextFrameDue);
                    } else if (nowDue - nextFrameDue > frameInterval) {
                        // 已经落后超过一整帧：重新对齐，不要连续突发补帧
                        nextFrameDue = nowDue;
                    }
                } else {
                    // 处于追赶/关闭延迟状态时，下次恢复延迟从当前时刻重新起算
                    nextFrameDue = std::chrono::steady_clock::now();
                }

                // 步骤 9：调试日志输出
                if (showDebugInfo_) {
                    logCounter++;
                    if (logCounter % Config::LOG_INTERVAL_FRAMES == 0) {
                        int expectedPos = GetExpectedVideoMs();
                        int diffMs = GetDiffMs();

                        DLOG("[FRAME %d] videoPos=%dms expectedPos=%dms diff=%+dms steady=%+dms | "
                            "audioPos=%ds | diffOffset=%+dms | "
                            "displayed=%d skipped=%d fps=%.2f | "
                            "shouldDelay=%s disableFrameDelay=%s disableFrameDelayUntilSync=%s | "
                            "autoDecodeOnly=%s inAutoMode=%s\n",
                            displayedFrames_,
                            videoPos,
                            expectedPos,
                            diffMs,
                            steadyDiffValid_ ? steadyDiffMs_ : 0,
                            GetAudioPositionS(),
                            diffOffsetMs_,
                            displayedFrames_,
                            skippedFrames_,
                            currentFPS_,
                            shouldDelay ? "YES" : "NO",
                            disableFrameDelay_ ? "YES" : "NO",
                            disableFrameDelayUntilSync_ ? "YES" : "NO",
                            enableAutoDecodeOnly_ ? "YES" : "NO",
                            inAutoDecodeOnlyMode_ ? "YES" : "NO");
                    }
                }
            }
        }
        catch (const std::exception& e) {
            DLOG("[FATAL] RenderLoop exception: %s\n", e.what());
        }
        catch (...) {
            DLOG("[FATAL] RenderLoop unknown exception\n");
        }

        isPlaying_.store(false, std::memory_order_release);
        inAutoDecodeOnlyMode_ = false;

        DLOG("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
        DLOG("Render loop stopped\n");
        DLOG("Total displayed: %d, skipped: %d, final FPS: %.2f\n",
            displayedFrames_, skippedFrames_, currentFPS_);
        DLOG("━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━\n");
    }

    // ============================================================================
    // 解码下一帧
    // ============================================================================

    bool Player::DecodeNextFrame(bool flush) {
        if (!flush) {
            // 正常解码模式
            while (true) {
                // 尝试从解码器接收已解码的帧
                int ret = avcodec_receive_frame(decoder_.videoCodecCtx, decoder_.frame);

                if (ret == 0) {
                    UpdateCurrentPtsFromFrame();
                    return true;
                }

                if (ret == AVERROR(EAGAIN)) {
                    // ✅ 解码器需要更多输入数据，继续读取 packet
                    // 不要直接 continue，而是读取下一个 packet
                }
                else if (ret == AVERROR_EOF) {
                    return false;
                }
                else {
                    DLOG("[DECODE] avcodec_receive_frame error: %d\n", ret);
                    return false;
                }

                // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
                // 读取下一个 packet 并发送给解码器
                // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
                ret = av_read_frame(decoder_.formatCtx, decoder_.packet);

                if (ret < 0) {
                    if (ret == AVERROR_EOF) {
                        // ✅ 文件结束，进入 flush 模式
                        DLOG("[DECODE] Reached EOF, flushing decoder...\n");
                        return DecodeNextFrame(true);
                    }
                    else {
                        DLOG("[DECODE] av_read_frame error: %d\n", ret);
                        return false;
                    }
                }

                // ✅ 跳过非视频流的 packet
                if (decoder_.packet->stream_index != decoder_.videoStreamIndex) {
                    av_packet_unref(decoder_.packet);
                    continue;
                }

                // ✅ 发送 packet 给解码器
                ret = avcodec_send_packet(decoder_.videoCodecCtx, decoder_.packet);
                av_packet_unref(decoder_.packet);

                if (ret < 0 && ret != AVERROR(EAGAIN)) {
                    DLOG("[DECODE] avcodec_send_packet error: %d\n", ret);
                    // ✅ 即使发送失败，也不应该返回 false，因为解码器可能还有缓冲的帧
                    // 继续循环尝试接收帧
                }

                // ✅ 循环回到开头，尝试接收帧
            }
        }
        else {
            // ✅ Flush 模式：刷新解码器缓冲区中的剩余帧
            // 第一次进入 flush 模式时发送 NULL packet
            static bool flushed = false;
            if (!flushed) {
                avcodec_send_packet(decoder_.videoCodecCtx, nullptr);
                flushed = true;
            }

            int ret = avcodec_receive_frame(decoder_.videoCodecCtx, decoder_.frame);

            if (ret == 0) {
                UpdateCurrentPtsFromFrame();
                return true;  // ✅ 成功输出缓冲帧
            }

            // ✅ flush 结束，重置标志
            flushed = false;
            return false;
        }
    }

    // ============================================================================
    // ✅ 重写同步逻辑：每帧检查延迟，音频更新时 seek
    // ============================================================================

    void Player::HandleSync() {
        int diffMs = GetDiffMs();  // diff = videoPos - expectedVideoPos

        // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
        // 场景 1：差距超过用户设定的容忍阈值 (diffOffsetMs_)
        //        → 执行 seek 跳转
        // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
        if (abs(diffMs) > diffOffsetMs_) {
            DLOG("[SYNC] diff=%+dms > tolerance=%dms, seeking...\n", diffMs, diffOffsetMs_);

            int expectedPos = GetExpectedVideoMs();
            int targetMs = expectedPos;
            if (targetMs < 0) targetMs = 0;

            DoSeekToFrame(targetMs);

            // seek 后恢复正常延迟
            disableFrameDelayUntilSync_ = false;

            // 统计跳过的帧数
            if (diffMs < 0) {
                int estimatedSkipped = (int)((-diffMs / 1000.0) * fps_);
                skippedFrames_ += estimatedSkipped;
                DLOG("[SYNC] Estimated skipped frames: %d\n", estimatedSkipped);
            }

            return;
        }

        // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
        // 场景 2/3/4：容忍范围内的追赶开关，带迟滞（hysteresis）
        //
        // 原来的写法是「diff < 0 就解除节流、|diff| < 10 就恢复」，
        // 而 diff 本身就在 0 附近抖动，于是逐帧来回翻：
        // 解码线程一会儿全速跑（产出 70+fps 突发）、一会儿又 sleep，
        // UI 每帧只取走一帧，多出来的就被三缓冲覆盖 —— 这就是丢帧的来源。
        // 现在只有落后超过 60ms 才进入追赶，回到 20ms 以内才退出，
        // 稳态下节流保持不变，产出平稳，丢帧自然消失。
        // ━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━━
        // 音频进度只有 1Hz，expectedPos 本身就是阶梯，diff 在 ±100ms 内来回属于正常；
        // 阈值太小会不停误触发追赶，而追赶在 60Hz 显示上只能靠「多解码再丢弃」，
        // 结果就是成片丢帧。这里把阈值放到 150ms，只在真正跑偏时才追赶。
        const int kCatchUpEnterMs = 150;
        const int kCatchUpExitMs = 50;

        if (!disableFrameDelayUntilSync_) {
            if (diffMs < -kCatchUpEnterMs) {
                DLOG("[SYNC] diff=%+dms, behind > %dms, disabling delay to catch up\n",
                    diffMs, kCatchUpEnterMs);
                disableFrameDelayUntilSync_ = true;
            }
        } else {
            if (diffMs > -kCatchUpExitMs) {
                DLOG("[SYNC] diff=%+dms, caught up, re-enabling delay\n", diffMs);
                disableFrameDelayUntilSync_ = false;
            }
        }
    }

    // ============================================================================
    // Seek 到指定帧
    // ============================================================================

    void Player::DoSeekToFrame(int64_t targetMs) {
        // ✅ 使用 %d 和显式转换，避免格式化问题
        int targetMsInt = (int)targetMs;
        DLOG("[SEEK] Seeking to %dms...\n", targetMsInt);

        // 转换为流时间基准
        int64_t targetTs = (int64_t)((targetMs / 1000.0) / decoder_.timeBase);

        // 向后定位到关键帧
        int ret = av_seek_frame(
            decoder_.formatCtx,
            decoder_.videoStreamIndex,
            targetTs,
            AVSEEK_FLAG_BACKWARD
        );

        if (ret < 0) {
            DLOG("[SEEK] av_seek_frame failed: %d\n", ret);
            return;
        }

        // 刷新解码器缓冲区
        avcodec_flush_buffers(decoder_.videoCodecCtx);

        // 从关键帧解码到目标帧
        int maxAttempts = 300;
        int decodedFrames = 0;

        while (maxAttempts-- > 0) {
            if (!DecodeNextFrame()) {
                DLOG("[SEEK] EOF reached during seek\n");
                break;
            }

            decodedFrames++;
            int currentPts = GetActualVideoPtsMs();

            // 容忍 40ms 误差（约 1 帧 @ 25fps）
            if (currentPts >= targetMsInt - 40) {
                int diffMs = currentPts - targetMsInt;
                DLOG("[SEEK] Reached target: decoded %d frames, videoPos=%dms, target=%dms, diff=%+dms\n",
                    decodedFrames, currentPts, targetMsInt, diffMs);
                break;
            }

            // 如果解码位置远超目标，说明出错了
            if (currentPts > targetMsInt + 1000) {
                DLOG("[SEEK] Overshot target by %dms, stopping\n", currentPts - targetMsInt);
                break;
            }
        }

        if (maxAttempts <= 0) {
            DLOG("[SEEK] Max attempts reached, giving up\n");
        }
    }

    // ============================================================================
// 将当前已解码帧复制到写入缓冲区并标记为 ready（供 UpdateTexture 使用）
// ============================================================================

bool Player::CopyCurrentFrameToReadyBuffer() {
    if (!decoder_.frame) return false;

    int writing = writingBuffer_.load(std::memory_order_acquire);
    if (writing < 0 || writing >= 3) {
        writing = 0;
        writingBuffer_.store(0, std::memory_order_relaxed);
    }

    if (useYuvShader_) {
        // YUV 模式：直接拷贝三个平面
        if (!planeY_[writing] || !planeU_[writing] || !planeV_[writing]) {
            DLOG("[STEP] CopyCurrentFrameToReadyBuffer: null YUV buffer at %d\n", writing);
            return false;
        }
        AVFrame* f = decoder_.frame;
        for (int row = 0; row < decoder_.originalHeight; ++row)
            memcpy(planeY_[writing] + row * yStride_,
                   f->data[0] + row * f->linesize[0],
                   decoder_.originalWidth);
        for (int row = 0; row < uvHeight_; ++row)
            memcpy(planeU_[writing] + row * uStride_,
                   f->data[1] + row * f->linesize[1],
                   uvWidth_);
        for (int row = 0; row < uvHeight_; ++row)
            memcpy(planeV_[writing] + row * vStride_,
                   f->data[2] + row * f->linesize[2],
                   uvWidth_);
    } else {
        // RGB 模式：通过 sws_scale 转换
        if (!frameBuffer_[writing] || !decoder_.swsCtx) {
            DLOG("[STEP] CopyCurrentFrameToReadyBuffer: null RGB buffer or swsCtx\n");
            return false;
        }
        uint8_t* dest[4]    = { frameBuffer_[writing], nullptr, nullptr, nullptr };
        int destLinesize[4] = { width_ * bytesPerPixel_, 0, 0, 0 };
        int res = sws_scale(
            decoder_.swsCtx,
            (const uint8_t* const*)decoder_.frame->data,
            decoder_.frame->linesize,
            0, decoder_.originalHeight,
            dest, destLinesize
        );
        if (res < 0) {
            DLOG("[STEP] sws_scale failed: %d\n", res);
            return false;
        }
    }

    // 缓冲区交换（与 RenderLoop 步骤6 相同逻辑）
    std::lock_guard<std::mutex> lock(swapMutex_);
    int displaying = displayingBuffer_.load(std::memory_order_acquire);
    readyBuffer_.store(writing, std::memory_order_release);

    int nextWriting = -1;
    for (int i = 0; i < 3; i++) {
        if (i != writing && i != displaying) { nextWriting = i; break; }
    }
    if (nextWriting < 0) nextWriting = (writing + 1) % 3;
    writingBuffer_.store(nextWriting, std::memory_order_release);

    return true;
}

// ============================================================================
// 逐帧前进：解码并显示下一帧（仅在暂停状态下有效）
// ============================================================================

void Player::StepForward() {
    if (!isLoaded_ || isPlaying_) {
        DLOG("[STEP] StepForward ignored: not loaded or currently playing\n");
        return;
    }

    DLOG("[STEP] StepForward from %dms\n", pausedPositionMs_);

    if (!DecodeNextFrame()) {
        DLOG("[STEP] StepForward: no more frames (EOF)\n");
        return;
    }

    // 跳过 PTS 无效帧（与 RenderLoop 保持一致）
    if (decoder_.frame->pts == AV_NOPTS_VALUE) {
        DLOG("[STEP] StepForward: frame has no valid PTS, skipping\n");
        return;
    }

    // 先更新位置，再写缓冲（顺序很重要：避免 UpdateTexture 读到旧 pausedPositionMs_）
    pausedPositionMs_ = GetActualVideoPtsMs();

    if (CopyCurrentFrameToReadyBuffer()) {
        displayedFrames_++;
        DLOG("[STEP] StepForward: now at %dms\n", pausedPositionMs_);
    }
}

// ============================================================================
// 逐帧后退：回退一帧并显示（仅在暂停状态下有效）
// ============================================================================

void Player::StepBackward() {
    if (!isLoaded_ || isPlaying_) {
        DLOG("[STEP] StepBackward ignored: not loaded or currently playing\n");
        return;
    }

    // 一帧时长（毫秒），回退时多跳一帧以保证落在目标帧之前的关键帧上
    int frameDurationMs = (fps_ > 0.0) ? (int)(1000.0 / fps_) : 40;
    int targetMs = pausedPositionMs_ - frameDurationMs;// * 2;
    if (targetMs < 0) targetMs = 0;

    DLOG("[STEP] StepBackward from %dms → seeking to %dms (frameDur=%dms)\n",
         pausedPositionMs_, targetMs, frameDurationMs);

    // DoSeekToFrame 内部会 seek 到关键帧后逐帧解码至 targetMs
    DoSeekToFrame(targetMs);

    if (!decoder_.frame || decoder_.frame->pts == AV_NOPTS_VALUE) {
        DLOG("[STEP] StepBackward: seek produced no valid frame\n");
        return;
    }

    pausedPositionMs_ = GetActualVideoPtsMs();

    if (CopyCurrentFrameToReadyBuffer()) {
        displayedFrames_++;
        DLOG("[STEP] StepBackward: now at %dms\n", pausedPositionMs_);
    }
}

    // ============================================================================
    // 重置计数器
    // ============================================================================

    void Player::ResetCounters() {
        displayedFrames_ = 0;
        skippedFrames_ = 0;
        fpsFrameCount_ = 0;
        currentFPS_ = 0.0;
        fpsCalcStartTime_ = std::chrono::steady_clock::now();
        disableFrameDelayUntilSync_ = false;
        pausedPositionMs_ = 0;
        inAutoDecodeOnlyMode_ = false;
        steadyDiffValid_ = false;
        steadyDiffMs_ = 0;
    }

    // ============================================================================
    // FFmpeg 清理
    // ============================================================================

    void Player::CleanupFFmpeg() {
        if (decoder_.swsCtx) {
            sws_freeContext(decoder_.swsCtx);
            decoder_.swsCtx = nullptr;
        }
        if (decoder_.frame) {
            av_frame_free(&decoder_.frame);
        }
        if (decoder_.packet) {
            av_packet_free(&decoder_.packet);
        }
        if (decoder_.videoCodecCtx) {
            avcodec_free_context(&decoder_.videoCodecCtx);
        }
        if (decoder_.audioCodecCtx) {
            avcodec_free_context(&decoder_.audioCodecCtx);
        }
        if (decoder_.formatCtx) {
            avformat_close_input(&decoder_.formatCtx);
        }

        decoder_.videoStreamIndex = -1;
        decoder_.audioStreamIndex = -1;
        decoder_.originalWidth = 0;
        decoder_.originalHeight = 0;
    }

} // namespace VideoPlayer
