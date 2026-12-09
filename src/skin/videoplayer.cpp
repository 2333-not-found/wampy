#include "skin.h"
#include "imgui.h"
#include "util/direntry.h"
#include "util/util.h"
#include <algorithm>
#include <cstddef>
#include <libintl.h>
#include <sys/stat.h>
#include <dirent.h>

#ifdef DESKTOP
#include <GL/gl.h>
#else
#include <GLES2/gl2.h>
#endif

// ============================================================================
// 匿名命名空间：内部数据结构和辅助函数（外部不可见）
// ============================================================================

namespace {

	const char* const SUPPORTED_VIDEO_EXTS[] = {".mp4", ".mkv", ".mov", ".avi", ".webm", ".wmv", ".mpg", ".mpeg" };
    // ----------------------------------------------------------------------------
    // 增强的目录条目结构
    // ----------------------------------------------------------------------------
    struct EnhancedEntry {
        enum Type { DIR, FILE, PARENT } type;
        std::string actualName;   // 原始文件名
        std::string displayName;  // 显示名称（带格式）
        std::string fullPath;     // 完整路径
    };

    // ----------------------------------------------------------------------------
    // 浏览器缓存结构
    // ----------------------------------------------------------------------------
    struct BrowserCache {
        std::string cachedPath;
        std::vector<EnhancedEntry> cachedEntries;
        bool needsRefresh = true;
    };

    // 全局缓存实例（仅在本文件可见）
    static BrowserCache g_browserCache;

    // ----------------------------------------------------------------------------
    // 静态工具函数
    // ----------------------------------------------------------------------------

    std::string NormalizePath(const std::string& path) {
        if (path.empty()) return "/";

        std::string result = path;

        // 确保以斜杠开头
        if (result[0] != '/') {
            result = "/" + result;
        }

        // 移除末尾的斜杠（除非是根目录）
        if (result.length() > 1 && result.back() == '/') {
            result.pop_back();
        }

        // 移除重复的斜杠
        size_t pos;
        while ((pos = result.find("//")) != std::string::npos) {
            result.replace(pos, 2, "/");
        }

        return result;
    }

    std::string JoinPath(const std::string& base, const std::string& name) {
        if (base.empty() || base == "/") {
            return "/" + name;
        }
        return base + "/" + name;
    }

    std::string GetParentPath(const std::string& path) {
        if (path == "/") return "/";

        size_t lastSlash = path.find_last_of('/');
        if (lastSlash == 0) {
            return "/";  // 父目录是根目录
        }
        return path.substr(0, lastSlash);
    }

    std::string RemoveExtension(const std::string& path) {
        size_t lastDot = path.find_last_of('.');
        size_t lastSlash = path.find_last_of('/');
        if (lastDot != std::string::npos &&
            (lastSlash == std::string::npos || lastDot > lastSlash)) {
            return path.substr(0, lastDot);
        }
        return path;
    }

    bool IsDirectory(const std::string& path) {
        struct stat st;
        return (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode));
    }

    // ----------------------------------------------------------------------------
    // 路径映射函数
    // ----------------------------------------------------------------------------

    std::string MapAudioToVideoDir(const std::string& audioPath) {
        // 1. 提取目录部分
        size_t lastSlash = audioPath.find_last_of('/');
        if (lastSlash == std::string::npos) {
            return "/contents";  // 无效路径，返回默认
        }

        std::string audioDir = audioPath.substr(0, lastSlash);

        // 2. 路径映射（优先处理绝对路径）
        std::string result;

        if (audioDir.rfind("/internal/", 0) == 0) {
            // 以 /internal/ 开头：/internal/Music -> /contents/Music
            result = "/contents" + audioDir.substr(9);  // strlen("/internal") = 9
        }
        else if (audioDir.rfind("/external/", 0) == 0) {
            // 以 /external/ 开头：/external/Music -> /contents_ext/Music
            result = "/contents_ext" + audioDir.substr(9);  // strlen("/external") = 9
        }
        else if (audioDir.rfind("internal/", 0) == 0) {
            // 以 internal/ 开头：internal/Music -> /contents/Music
            result = "/contents/" + audioDir.substr(9);
        }
        else if (audioDir.rfind("external/", 0) == 0) {
            // 以 external/ 开头：external/Music -> /contents_ext/Music
            result = "/contents_ext/" + audioDir.substr(9);
        }
        else {
            // 无法映射，返回默认路径
            DLOG("Warning: Cannot map audio path: %s\n", audioPath.c_str());
            result = "/contents";
        }

        return NormalizePath(result);
    }

    std::string FindMatchingVideo(const std::string& audioPath) {
        // 1. 先转换路径到 /contents/ 或 /contents_ext/
        std::string mappedPath = audioPath;

        if (audioPath.rfind("internal/", 0) == 0) {
            mappedPath = "/contents/" + audioPath.substr(9);
        }
        else if (audioPath.rfind("external/", 0) == 0) {
            mappedPath = "/contents_ext/" + audioPath.substr(9);
        }
        else if (audioPath.rfind("/internal/", 0) == 0) {
            mappedPath = "/contents" + audioPath.substr(9);
        }
        else if (audioPath.rfind("/external/", 0) == 0) {
            mappedPath = "/contents_ext" + audioPath.substr(9);
        }

        // 2. 去掉扩展名
        std::string base = RemoveExtension(mappedPath);

        // 3. 尝试各种视频格式
        for (const char* ext : SUPPORTED_VIDEO_EXTS) {
            std::string candidate = base + ext;
            struct stat buffer;
            if (stat(candidate.c_str(), &buffer) == 0) {
                DLOG("Found matching video: %s\n", candidate.c_str());
                return candidate;
            }
        }

        return "";  // 未找到匹配的视频
    }

    // ----------------------------------------------------------------------------
    // 目录遍历函数
    // ----------------------------------------------------------------------------

    std::vector<EnhancedEntry> GetRootEntries() {
        std::vector<EnhancedEntry> entries;

        // 检查 /contents 是否存在
        if (IsDirectory("/contents")) {
            EnhancedEntry entry;
            entry.type = EnhancedEntry::DIR;
            entry.actualName = "contents";
            entry.displayName = "[DIR] contents";
            entry.fullPath = "/contents";
            entries.push_back(entry);
        }

        // 检查 /contents_ext 是否存在
        if (IsDirectory("/contents_ext")) {
            EnhancedEntry entry;
            entry.type = EnhancedEntry::DIR;
            entry.actualName = "contents_ext";
            entry.displayName = "[DIR] contents_ext";
            entry.fullPath = "/contents_ext";
            entries.push_back(entry);
        }

        // 根目录不需要 ".." 条目
        return entries;
    }

    std::vector<EnhancedEntry> GetDirectoryEntries(const std::string& path) {
        std::vector<EnhancedEntry> result;

        // 1. 获取子目录
        std::vector<directoryEntry> rawDirs;
        listdirs(path.c_str(), &rawDirs);

        for (const auto& raw : rawDirs) {
            // 过滤掉 . 和 ..
            if (raw.name == "." || raw.name == "..") continue;

            EnhancedEntry entry;
            entry.type = EnhancedEntry::DIR;
            entry.actualName = raw.name;
            entry.displayName = "[DIR] " + raw.name;
            entry.fullPath = JoinPath(path, raw.name);
            result.push_back(entry);
        }

        // 2. 获取视频文件
        for (const char* ext : SUPPORTED_VIDEO_EXTS) {
            std::vector<directoryEntry> rawFiles;
            listdir(path.c_str(), &rawFiles, ext);

            for (const auto& raw : rawFiles) {
                EnhancedEntry entry;
                entry.type = EnhancedEntry::FILE;
                entry.actualName = raw.name;
                entry.displayName = raw.name;
                entry.fullPath = JoinPath(path, raw.name);
                result.push_back(entry);
            }
        }

        return result;
    }

    std::vector<EnhancedEntry> GetEntriesForPath(const std::string& path) {
        std::vector<EnhancedEntry> entries;

        if (path == "/") {
            // 根目录特殊处理
            entries = GetRootEntries();
        }
        else {
            // 验证目录是否存在
            if (!IsDirectory(path)) {
                DLOG("Error: Directory does not exist: %s\n", path.c_str());
                return {};
            }

            // 获取目录内容
            entries = GetDirectoryEntries(path);

            // 添加返回上级条目（放在开头）
            EnhancedEntry parent;
            parent.type = EnhancedEntry::PARENT;
            parent.displayName = "..";
            parent.actualName = "..";
            parent.fullPath = GetParentPath(path);
            entries.insert(entries.begin(), parent);
        }

        return entries;
    }

    // ----------------------------------------------------------------------------
    // 视频画面绘制
    //
    // ✅ 优化：GPU(YUV) 模式下不再经过「解码帧 → 800x600 RGB 纹理 → ImGui 再采样」
    //    这一整遍离屏合成，而是在 ImGui 的绘制批次里用一个 YUV 着色器直接画到
    //    最终帧缓冲上：
    //      · 顶点/UV 复用 ImGui 自己的 ImDrawVert 数据（位置、裁剪完全一致）；
    //      · 投影矩阵从 ImGui 后端程序里原样拷来，所以不需要关心本机的旋转/原点；
    //      · 画完插入 ImDrawCallback_ResetRenderState，把状态还给 ImGui。
    //    这样每帧少一次全屏写 + 一次全屏采样，GPU 填充率紧张的 Mali 上收益最大。
    // ----------------------------------------------------------------------------
    void BindYuvShaderForImGui(const ImDrawList*, const ImDrawCmd* cmd) {
        auto* player = static_cast<VideoPlayer::Player*>(cmd->UserCallbackData);
        if (player == nullptr || !player->UseDirectYuvDraw()) {
            return;
        }

        // 1) 拿到 ImGui 后端当前的投影矩阵（它自己按 DisplaySize 算好的）
        GLint imguiProgram = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &imguiProgram);

        GLfloat proj[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        if (imguiProgram != 0) {
            GLint loc = glGetUniformLocation((GLuint)imguiProgram, "ProjMtx");
            if (loc >= 0) {
                glGetUniformfv((GLuint)imguiProgram, loc, proj);
            }
        }

        // 2) 换成 YUV 程序，设置同一套投影与三个采样器
        glUseProgram(player->GetYuvProgram());
        glUniformMatrix4fv(player->GetYuvProjLoc(), 1, GL_FALSE, proj);
        glUniform1i(player->GetYuvLocY(), 0);
        glUniform1i(player->GetYuvLocU(), 1);
        glUniform1i(player->GetYuvLocV(), 2);

        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, player->GetYuvTexU());
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, player->GetYuvTexV());
        glActiveTexture(GL_TEXTURE0);   // 后端会把画面纹理绑到 0 号单元（= Y 平面）

        // 3) 顶点来自 ImGui 当前绑定的 VBO，按 ImDrawVert 布局重新指向
        GLint posLoc = player->GetYuvPosLoc();
        GLint uvLoc = player->GetYuvUvLoc();
        if (posLoc >= 0) {
            glEnableVertexAttribArray((GLuint)posLoc);
            glVertexAttribPointer((GLuint)posLoc, 2, GL_FLOAT, GL_FALSE, sizeof(ImDrawVert),
                                  (const GLvoid*)offsetof(ImDrawVert, pos));
        }
        if (uvLoc >= 0) {
            glEnableVertexAttribArray((GLuint)uvLoc);
            glVertexAttribPointer((GLuint)uvLoc, 2, GL_FLOAT, GL_FALSE, sizeof(ImDrawVert),
                                  (const GLvoid*)offsetof(ImDrawVert, uv));
        }
    }

    void DrawVideoImage(ImDrawList* drawList, VideoPlayer::Player& player, ImVec2 pMin, ImVec2 pMax) {
        if (drawList == nullptr) {
            return;
        }

        if (player.UseDirectYuvDraw()) {
            drawList->AddCallback(BindYuvShaderForImGui, &player);
            drawList->AddImage((void*)(intptr_t)player.GetYuvTexY(), pMin, pMax);
            drawList->AddCallback(ImDrawCallback_ResetRenderState, nullptr);
        } else {
            drawList->AddImage((void*)(intptr_t)player.GetDisplayTexture(), pMin, pMax);
        }
    }

} // anonymous namespace

// ============================================================================
// Skin 类成员函数实现（外部可见）
// ============================================================================

void Skin::TabVideoPlayer() {
    // 始终更新纹理（包括全屏模式）
    videoPlayer.UpdateTexture();

    // 自动/手动选择逻辑
    if (!videoManualSelect) {
        // 自动模式：跟随音频路径
        std::string currentAudio = connector->status.Filename;

        if (!currentAudio.empty() && currentAudio != lastAudioPath) {
            lastAudioPath = currentAudio;

            // 查找匹配的视频
            std::string matchedVideo = FindMatchingVideo(currentAudio);
            videoSelectedPath = matchedVideo;

            // 更新浏览路径并标记需要刷新
            std::string newBrowsePath = MapAudioToVideoDir(currentAudio);
            if (newBrowsePath != g_browserCache.cachedPath) {
                g_browserCache.cachedPath = newBrowsePath;
                g_browserCache.needsRefresh = true;
            }

            DLOG("Audio changed: %s\n", currentAudio.c_str());
            DLOG("Matched video: %s\n", matchedVideo.empty() ? "(none)" : matchedVideo.c_str());
            DLOG("Browse path: %s\n", g_browserCache.cachedPath.c_str());

            // ✅ 新增：如果正在播放视频，自动切换
            if (videoPlayer.IsPlaying() && !matchedVideo.empty()) {
                DLOG("[AUTO-SWITCH] Unloading current video...\n");
                videoPlayer.Stop();  // Stop 会调用 Unload

                DLOG("[AUTO-SWITCH] Loading new video: %s\n", matchedVideo.c_str());
                bool loaded = videoPlayer.Load(matchedVideo);

                if (loaded) {
                    DLOG("[AUTO-SWITCH] Video loaded successfully, starting playback\n");

                    // 如果启用音频控制，确保音频位置归零
                    if (connector && videoPlayer.GetControlAudio()) {
                        Connector::SetPosition(connector, 0);
                    }

                    videoPlayer.Play();
                    videoLoadStatus = gettext("✓ Auto-loaded");
                }
                else {
                    DLOG("[AUTO-SWITCH] Failed to load video\n");
                    videoLoadStatus = gettext("✗ Auto-load failed");
                }
            }
        }
    }
    // ✅ 手动选择模式：仅受 explorer 选择影响

    // 全屏模式
    if (videoFullscreen) {
        DrawFullscreenVideo();
        //        return;
    }

    // 加粗滚动条
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 40.0f);

    // 普通模式（带滚动区域）
    ImGui::BeginChild("VideoPlayerScroll", ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);

    // ========================================================================
    // Checkboxes（第一行）
    // ========================================================================
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    bool disableFrameskip = !videoPlayer.GetEnableFrameskip();
    if (ImGui::Checkbox(gettext("Disable frameskip"), &disableFrameskip)) {
        videoPlayer.SetEnableFrameskip(!disableFrameskip);
    }

    ImGui::SameLine(300);
    bool disableAudioControl = !videoPlayer.GetControlAudio();
    if (ImGui::Checkbox(gettext("Disable audio control"), &disableAudioControl)) {
        videoPlayer.SetControlAudio(!disableAudioControl);
    }

    // ========================================================================
    // Checkboxes（第二行）
    // ========================================================================
    bool showDebug = videoPlayer.GetShowDebugInfo();
    if (ImGui::Checkbox(gettext("Show debug info"), &showDebug)) {
        videoPlayer.SetShowDebugInfo(showDebug);
    }

    ImGui::SameLine(300);
    if (ImGui::Checkbox(gettext("Manual Select"), &videoManualSelect)) {
        if (videoManualSelect) {
            DLOG("Manual select enabled: video path will only change via explorer\n");
        }
        else {
            DLOG("Auto mode enabled: video path will follow audio\n");
            lastAudioPath = "";
        }
    }

    // ========================================================================
    // Checkboxes（第三行）
    // ========================================================================
    bool disableDelay = videoPlayer.GetDisableFrameDelay();
    if (ImGui::Checkbox(gettext("Disable frame delay"), &disableDelay)) {
        videoPlayer.SetDisableFrameDelay(disableDelay);
    }

    ImGui::SameLine(300);
    // ✅ 新增：仅解码不渲染
    bool decodeOnly = videoPlayer.GetDecodeOnly();
    if (ImGui::Checkbox(gettext("Decode only (no render)"), &decodeOnly)) {
        videoPlayer.SetDecodeOnly(decodeOnly);
        DLOG("Decode-only mode: %s\n", decodeOnly ? "ENABLED" : "DISABLED");
    }

    // ========================================================================
    // Checkboxes（第四行 - Auto Decode-Only）
    // ========================================================================
    bool enableAutoDecodeOnly = videoPlayer.GetEnableAutoDecodeOnly();
    bool isFrameskipDisabled = !videoPlayer.GetEnableFrameskip();

    if (isFrameskipDisabled) {
        ImGui::BeginDisabled();
    }

    if (ImGui::Checkbox(gettext("Auto Decode-Only (lag >150ms)"), &enableAutoDecodeOnly)) {
        videoPlayer.SetEnableAutoDecodeOnly(enableAutoDecodeOnly);
        DLOG("Auto Decode-Only mode: %s\n", enableAutoDecodeOnly ? "ENABLED" : "DISABLED");
    }

    if (isFrameskipDisabled) {
        ImGui::EndDisabled();

        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip(gettext("Requires frameskip to be enabled"));
        }
    }

    // 状态指示器
    if (enableAutoDecodeOnly && videoPlayer.IsInAutoDecodeOnlyMode()) {
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.6f, 0.2f, 1.0f));
        ImGui::Text("⚡ ACTIVE");
        ImGui::PopStyleColor();

        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(gettext("Currently skipping rendering to catch up\ndiff < -150ms"));
        }
    }

    // ========================================================================
    // Checkboxes（第五行 - Force sws_scale）
    // ========================================================================
    ImGui::SameLine(300);
    bool forceSwsScale = videoPlayer.GetForceSwsScale();
    if (ImGui::Checkbox(gettext("Force CPU (sws_scale)"), &forceSwsScale)) {
        videoPlayer.SetForceSwsScale(forceSwsScale);
        DLOG("Force sws_scale: %s\n", forceSwsScale ? "ENABLED" : "DISABLED");
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(gettext("Takes effect on next Load"));
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);
    ImGui::Separator();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // Video Explorer 按钮（类似 Recording settings）
    // ========================================================================
    ImGui::Text(gettext("Video Explorer:"));
    ImGui::SameLine();

    // 显示当前浏览路径
    std::string displayPath = g_browserCache.cachedPath;
    if (displayPath.empty()) {
        displayPath = gettext("(Not set)");
    }
    else if (displayPath.length() > 50) {
        displayPath = "..." + displayPath.substr(displayPath.length() - 47);
    }

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
    ImGui::Text("%s", displayPath.c_str());
    ImGui::PopStyleColor();

    ImGui::SameLine();

    float buttonSize = 50.0f;
    if (ImGui::Button(gettext("Browse"), ImVec2(120, buttonSize))) {
        // 初始化浏览路径
        if (g_browserCache.cachedPath.empty()) {
            if (!connector->status.Filename.empty()) {
                g_browserCache.cachedPath = MapAudioToVideoDir(connector->status.Filename);
            }
            else {
                g_browserCache.cachedPath = "/";
            }
            g_browserCache.needsRefresh = true;
        }

        // 标准化路径并刷新
        g_browserCache.cachedPath = NormalizePath(g_browserCache.cachedPath);

        // 仅在需要时刷新条目列表
        if (g_browserCache.needsRefresh) {
            g_browserCache.cachedEntries = GetEntriesForPath(g_browserCache.cachedPath);
            g_browserCache.needsRefresh = false;
            DLOG("Browser refreshed: %s (%zu entries)\n",
                g_browserCache.cachedPath.c_str(),
                g_browserCache.cachedEntries.size());
        }

        ImGui::OpenPopup(gettext("Video Explorer"));
    }

    // ========================================================================
    // Video Explorer Popup 模态窗口（居中显示）
    // ========================================================================
    ImGui::SetNextWindowPos(ImVec2(windowSize.x / 2, windowSize.y / 2), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal(gettext("Video Explorer"), nullptr,
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoScrollbar)) {

        ImGui::NewLine();

        ImGui::Text(gettext("Current Path:"));
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.8f, 1.0f, 1.0f));
        ImGui::Text("%s", g_browserCache.cachedPath.c_str());
        ImGui::PopStyleColor();

        ImGui::NewLine();

        // 文件列表区域
        ImGui::PushStyleVar(ImGuiStyleVar_GrabMinSize, 40.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 40.0f);
        ImGui::BeginChild("FileList", ImVec2(700, 400), true, ImGuiWindowFlags_AlwaysVerticalScrollbar);

        // ✅ 使用索引生成唯一 ID，并预先处理空名称
        for (size_t idx = 0; idx < g_browserCache.cachedEntries.size(); ++idx) {
            const auto& entry = g_browserCache.cachedEntries[idx];
            bool isSelected = (entry.fullPath == videoSelectedPath);

            // ✅ 核心修复：确保 displayName 永远不为空
            std::string displayName = entry.displayName;
            if (displayName.empty()) {
                displayName = "<empty>";
                DLOG("[WARN] Empty displayName at index %zu, fullPath: %s\n", idx, entry.fullPath.c_str());
            }

            // 设置不同类型的颜色
            if (entry.type == EnhancedEntry::PARENT) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 0.5f, 1.0f));  // 黄色
            }
            else if (entry.type == EnhancedEntry::DIR) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.8f, 1.0f, 1.0f));  // 蓝色
            }
            else {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));  // 白色
            }

            // ✅ 使用 PushID 确保唯一性
            ImGui::PushID(static_cast<int>(idx));

            // ✅ 现在 displayName 保证不为空，可以安全使用
            if (ImGui::Selectable(displayName.c_str(), isSelected, 0, ImVec2(0, 40))) {
                switch (entry.type) {
                case EnhancedEntry::PARENT:
                    // 返回上级目录
                    g_browserCache.cachedPath = entry.fullPath;
                    g_browserCache.cachedEntries = GetEntriesForPath(g_browserCache.cachedPath);
                    DLOG("Navigate up to: %s\n", g_browserCache.cachedPath.c_str());
                    break;

                case EnhancedEntry::DIR:
                    // 进入子目录
                    g_browserCache.cachedPath = entry.fullPath;
                    g_browserCache.cachedEntries = GetEntriesForPath(g_browserCache.cachedPath);
                    DLOG("Navigate to: %s\n", g_browserCache.cachedPath.c_str());
                    break;

                case EnhancedEntry::FILE:
                    // ✅ 修改：选择文件时更新路径
                    videoSelectedPath = entry.fullPath;
                    DLOG("Selected video: %s\n", videoSelectedPath.c_str());
                    break;
                }
            }

            ImGui::PopID();  // ✅ 必须配对调用
            ImGui::PopStyleColor();
        }

        ImGui::EndChild();
        ImGui::PopStyleVar(2);

        ImGui::NewLine();

        // 显示当前选择的文件
        if (!videoSelectedPath.empty()) {
            ImGui::Text(gettext("Selected:"));
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 1.0f, 0.5f, 1.0f));

            std::string selectedDisplay = videoSelectedPath;
            if (selectedDisplay.length() > 70) {
                selectedDisplay = "..." + selectedDisplay.substr(selectedDisplay.length() - 57);
            }

            ImGui::Text("%s", selectedDisplay.c_str());
            ImGui::PopStyleColor();
        }
        else {
            ImGui::TextDisabled(gettext("No file selected"));
        }

        ImGui::NewLine();

        // OK 按钮（右对齐）
        ImGui::SetCursorPosX(ImGui::GetContentRegionMax().x - 120);
        if (ImGui::Button("OK", ImVec2(120, buttonSize))) {
            ImGui::CloseCurrentPopup();
        }

        ImGui::EndPopup();
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // 当前路径显示
    // ========================================================================
    ImGui::Text(gettext("Current audio:"));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.7f, 0.7f, 0.7f, 1.0f));
    ImGui::TextWrapped("%s", connector->status.Filename.empty() ? gettext("(No audio)") : connector->status.Filename.c_str());
    ImGui::PopStyleColor();

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5);
    ImGui::Text(gettext("Current video:"));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.8f, 1.0f, 1.0f));

    // ✅ 修改：简化显示逻辑
    std::string videoPathToDisplay;
    if (!videoSelectedPath.empty()) {
        videoPathToDisplay = videoSelectedPath;
        if (videoManualSelect) {
            videoPathToDisplay += " 🔒";
        }
    }
    else if (videoPlayer.IsLoaded()) {
        videoPathToDisplay = videoPlayer.GetCurrentPath();
    }
    else {
        videoPathToDisplay = gettext("(No video)");
    }

    ImGui::TextWrapped("%s", videoPathToDisplay.c_str());
    ImGui::PopStyleColor();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // Load 按钮
    // ========================================================================
    std::string pathToLoad;
    bool canLoad = false;

    if (!videoSelectedPath.empty()) {
        pathToLoad = videoSelectedPath;
        canLoad = true;
    }

    if (canLoad && (!videoPlayer.IsLoaded() || videoPlayer.GetCurrentPath() != pathToLoad)) {
        if (ImGui::Button(gettext("Load Video"), ImVec2(200, 50))) {
            bool loaded = videoPlayer.Load(pathToLoad);
            if (loaded) {
                DLOG("Video loaded successfully: %s\n", pathToLoad.c_str());
                videoLoadStatus = gettext("✓ Loaded");

                // 如果启用音频控制，暂停并归零
                if (connector && videoPlayer.GetControlAudio()) {
                    Connector::Pause(connector, nullptr);
                    Connector::SetPosition(connector, 0);
                }
            }
            else {
                DLOG("Video load failed: %s\n", pathToLoad.c_str());
                videoLoadStatus = gettext("✗ Failed");
            }
        }
    }
    else {
        ImGui::BeginDisabled();
        ImGui::Button(gettext("Load Video"), ImVec2(200, 50));
        ImGui::EndDisabled();
    }

    if (!videoLoadStatus.empty()) {
        ImGui::SameLine();
        ImGui::Text("%s", videoLoadStatus.c_str());
        if (ImGui::InvisibleButton("##loadStatus", ImVec2(200, 30))) {
            videoLoadStatus = "";
        }
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);
    ImGui::Separator();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // 调试信息
    // ========================================================================
    if (videoPlayer.IsLoaded() && videoPlayer.GetShowDebugInfo()) {
        const auto& vInfo = videoPlayer.GetVideoInfo();
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.6f, 0.6f, 0.6f, 1.0f));
        ImGui::PushTextWrapPos(ImGui::GetCursorPos().x + 760.0f);

        // 第 1 行：分辨率、原生帧率、编码器
        ImGui::Text("Resolution: %dx%d  Native FPS: %.2f  Codec: %s",
            vInfo.width,
            vInfo.height,
            vInfo.fps,
            vInfo.codecName.c_str());

        // ✅ 修复：第 2 行（避免 video=-1ms 闪烁）
        int videoPos = videoPlayer.GetVideoPositionMs();
        int audioPos = videoPlayer.GetAudioPositionS();
        // ✅ 用扣除「音频时钟稳态锚定偏差」后的 diff 显示，否则音画同步时也会长期显示 +500~800ms
        int diffMs = videoPlayer.GetDisplayDiffMs();

        if (videoPos >= 0) {
            if (videoPlayer.HasSteadyDiff()) {
                ImGui::Text("video=%dms  audio=%ds  diff=%+dms  (audio clock offset %+dms)",
                    videoPos, audioPos, diffMs, videoPlayer.GetSteadyDiffMs());
            } else {
                ImGui::Text("video=%dms  audio=%ds  diff=%+dms",
                    videoPos, audioPos, diffMs);
            }
        }
        else {
            ImGui::Text("video=<waiting>  audio=%ds  diff=0ms", audioPos);
        }

        // 第 3 行：displayed, skipped, fps
        ImGui::Text("displayed=%d  skipped=%d  fps=%.2f",
            videoPlayer.GetDisplayedFrames(),
            videoPlayer.GetSkippedFrames(),
            videoPlayer.GetCurrentFPS());

        // ✅ 方便验证优化效果：UI 帧率 + 本帧贴图上传耗时
        ImGui::Text("UI: %.1f FPS  (%.2f ms/frame)  upload=%.2f ms",
            ImGui::GetIO().Framerate,
            1000.0f / (ImGui::GetIO().Framerate > 0.0f ? ImGui::GetIO().Framerate : 1.0f),
            videoPlayer.GetUploadMs());

        // 第 4 行：延迟状态
        bool shouldDelay = videoPlayer.GetShouldDelay();
        bool disableDelay = videoPlayer.GetDisableFrameDelay();
        bool untilSync = videoPlayer.GetDisableFrameDelayUntilSync();
        bool visible = videoPlayer.GetVideoVisible();

        ImGui::Text("shouldDelay=%s  disableFrameDelay=%s  disableUntilSync=%s  visible=%s",
            shouldDelay ? "YES" : "NO",
            disableDelay ? "YES" : "NO",
            untilSync ? "YES" : "NO",
            visible ? "YES" : "NO");

        // 第 5 行：同步状态
        ImVec4 color;
        const char* status;
        if (videoPos < 0) {
            color = ImVec4(0.7f, 0.7f, 0.7f, 1.0f);
            status = "⏳ Waiting for valid frame...";
        }
        else if (abs(diffMs) < 100) {
            color = ImVec4(0.4f, 1.0f, 0.4f, 1.0f);  // PLEASANT_GREEN
            status = "✓ Synced";
        }
        else {
            color = ImVec4(1.0f, 0.4f, 0.3f, 1.0f);
            status = "✗ Out of sync";
        }
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::Text("%s", status);
        ImGui::PopStyleColor();

        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();

        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);
        ImGui::Separator();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);
    }

    // ========================================================================
    // 播放控制
    // ========================================================================
    bool canControl = videoPlayer.IsLoaded();
    if (!canControl) ImGui::BeginDisabled();

    if (videoPlayer.IsPlaying()) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.5f, 0.2f, 1.0f));
        if (ImGui::Button("⏸ Pause", ImVec2(180, 60))) {
            videoPlayer.Pause();
        }
        ImGui::PopStyleColor();
    }
    else {
        if (ImGui::Button("▶ Play", ImVec2(180, 60))) {
            videoPlayer.Play();
        }
    }

    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Button, BUTTON_RED);
    if (ImGui::Button("⏹ Stop", ImVec2(180, 60))) {
        videoPlayer.Stop();
        videoSelectedPath = "";
    }
    ImGui::PopStyleColor();

    // ✅ 跳转按钮（百分比模式）
    ImGui::SameLine();
    if (ImGui::Button("⏪ -15s", ImVec2(120, 60))) {
        if (connector && !connector->playlist.empty()) {
            int currentPosS = connector->status.Elapsed;
            int totalDurationS = connector->playlist.at(0).Duration;

            if (totalDurationS > 0) {
                int newPosS = std::max(0, currentPosS - 15);
                int percent = (newPosS * 100) / totalDurationS;

                Connector::SetPosition(connector, percent);
                DLOG("Seek backward: %ds -> %ds (%.1f%%)\n",
                    currentPosS, newPosS, percent / 100.0f);
            }
        }
    }

    ImGui::SameLine();
    if (ImGui::Button("⏩ +15s", ImVec2(120, 60))) {
        if (connector && !connector->playlist.empty()) {
            int currentPosS = connector->status.Elapsed;
            int totalDurationS = connector->playlist.at(0).Duration;

            if (totalDurationS > 0) {
                int newPosS = std::min(totalDurationS, currentPosS + 15);
                int percent = (newPosS * 100) / totalDurationS;

                Connector::SetPosition(connector, percent);
                DLOG("Seek forward: %ds -> %ds (%.1f%%)\n",
                    currentPosS, newPosS, percent / 100.0f);
            }
        }
    }

    // 暂停后才显示逐帧按钮    
    if (!videoPlayer.IsPlaying() && videoPlayer.IsLoaded()) {
        if (ImGui::Button("◀ -1 frame"))  videoPlayer.StepBackward();
        ImGui::SameLine();
        if (ImGui::Button("+1 frame ▶"))  videoPlayer.StepForward();
    }

    if (!canControl) ImGui::EndDisabled();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // Diff offset 滑块
    // ========================================================================
    ImGui::Text(gettext("Sync offset (ms):"));
    ImGui::PushItemWidth(760);

    static bool diffOffsetInitialized = false;
    static int diffOffset = 1000;  // ✅ 默认值

    if (!diffOffsetInitialized) {
        diffOffset = 1000;  // ✅ 第一次运行时
        videoPlayer.SetDiffOffset(diffOffset);
        diffOffsetInitialized = true;
    }

    if (ImGui::SliderInt("##diffOffset", &diffOffset, 0, 5000, "%d ms")) {
        videoPlayer.SetDiffOffset(diffOffset);
    }
    ImGui::PopItemWidth();
    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

    // ========================================================================
    // 视频画面（带可见性检测）
    // ========================================================================
    if (videoPlayer.IsLoaded() && videoPlayer.GetDisplayTexture()) {
        ImGui::Separator();
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 10);

        int vidWidth = videoPlayer.GetWidth();
        int vidHeight = videoPlayer.GetHeight();
        float aspectRatio = (float)vidWidth / vidHeight;

        float displayWidth = 700.0f;
        float displayHeight = displayWidth / aspectRatio;

        // 可见性检测
        ImVec2 cursorPos = ImGui::GetCursorScreenPos();
        ImRect clipRect = ImGui::GetCurrentWindow()->ClipRect;

        bool visible = (cursorPos.y < clipRect.Max.y &&
            cursorPos.y + displayHeight > clipRect.Min.y);

        videoPlayer.SetVideoVisible(visible);

        if (visible) {
            ImVec2 imagePos = ImGui::GetCursorScreenPos();
            ImGui::Dummy(ImVec2(displayWidth, displayHeight));
            DrawVideoImage(ImGui::GetWindowDrawList(), videoPlayer,
                imagePos, ImVec2(imagePos.x + displayWidth, imagePos.y + displayHeight));

            if (ImGui::IsItemClicked()) {
                videoFullscreen = true;
                DLOG("Entered fullscreen\n");
            }
        }
        else {
            ImGui::Dummy(ImVec2(displayWidth, displayHeight));

            // 可选：显示提示
            ImVec2 textSize = ImGui::CalcTextSize("(Video hidden - scroll to view)");
            ImVec2 dummyStart = ImGui::GetItemRectMin();
            ImGui::SetCursorScreenPos(ImVec2(dummyStart.x + (displayWidth - textSize.x) / 2,
                dummyStart.y + displayHeight / 2 - textSize.y / 2));
            ImGui::TextDisabled("(Video hidden - scroll to view)");
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + displayHeight / 2 + textSize.y / 2);
        }

        ImGui::Dummy(ImVec2(0, 100));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.5f, 0.5f, 0.5f, 1.0f));
        ImGui::Text("Resolution: %dx%d | Click to fullscreen", vidWidth, vidHeight);
        ImGui::PopStyleColor();
    }

    ImGui::EndChild();
    ImGui::PopStyleVar();  // 弹出滚动条样式
}

void Skin::DrawFullscreenVideo() {
    if (!videoPlayer.IsLoaded() || !videoPlayer.GetDisplayTexture()) {
        videoFullscreen = false;
        return;
    }

    int vidWidth = videoPlayer.GetWidth();
    int vidHeight = videoPlayer.GetHeight();
    float aspectRatio = (float)vidWidth / vidHeight;

    float displayWidth = windowSize.x;
    float displayHeight = windowSize.y;
    float windowAspect = windowSize.x / windowSize.y;

    if (aspectRatio > windowAspect) {
        displayHeight = displayWidth / aspectRatio;
    }
    else {
        displayWidth = displayHeight * aspectRatio;
    }

    float offsetX = (windowSize.x - displayWidth) / 2.0f;
    float offsetY = (windowSize.y - displayHeight) / 2.0f;

    // 黑色背景
    ImDrawList* drawList = ImGui::GetWindowDrawList();
    ImVec2 windowPos = ImGui::GetWindowPos();
    drawList->AddRectFilled(windowPos,
        ImVec2(windowPos.x + windowSize.x, windowPos.y + windowSize.y),
        IM_COL32(0, 0, 0, 255));

    // 绘制视频
    ImVec2 videoMin(windowPos.x + offsetX, windowPos.y + offsetY);
    ImVec2 videoMax(windowPos.x + offsetX + displayWidth, windowPos.y + offsetY + displayHeight);

    DrawVideoImage(drawList, videoPlayer, videoMin, videoMax);

    // 检测点击退出
    ImGui::SetCursorPos(ImVec2(0, 0));
    if (ImGui::InvisibleButton("##fullscreenExit", windowSize)) {
        videoFullscreen = false;
        DLOG("Exited fullscreen (click)\n");
    }
}
