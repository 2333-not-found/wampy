#include "skin.h"
#include <sys/mman.h>
#include <fcntl.h>
#include "hagoromoStatus.h"  // ← 改这里

void Skin::TabDebug() {
    // 加粗滚动条
    ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 40.0f);
    ImGui::BeginChild("DebugTabScroll", ImVec2(0, 0), false, ImGuiWindowFlags_AlwaysVerticalScrollbar);

    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f, 15.0f));
    ImGui::SeparatorText(gettext("Debug"));

    if (ImGui::Checkbox(gettext("Skin debug"), &config->debug)) {
        winamp.debug = config->debug;
        cassette.debug = config->debug;
        config->Save();
    }
    ImGui::PopStyleVar();  // 结束 ItemSpacing

    if (ImGui::Button(gettext("Start ADB daemon (next boot)"))) {
        startADB();
    }
    if (ImGui::Button(gettext("Create log file"))) {
        createDump();
    }
    if (ImGui::Checkbox(gettext("Limit fps"), &config->limitFPS)) {
        config->Save();
    }
    ImGui::NewLine();

    // ========== 新增：直接读取 Hagoromo 毫秒进度 ==========
    ImGui::SeparatorText("Hagoromo Direct Access");

    static int elapsedMs = 0;
    static int elapsedSec = 0;
    static std::string statusMsg = "Not connected";
    static bool autoRefresh = false;

    if (ImGui::Button("Read Hagoromo Status") || autoRefresh) {
        int fd = shm_open(HAGOROMO_STATUS_SHM_PATH, O_RDONLY, 0);
        if (fd == -1) {
            statusMsg = "Failed: shm_open - " + std::string(strerror(errno));
            elapsedMs = 0;
            elapsedSec = 0;
        }
        else {
            HagoromoStatus* status = static_cast<HagoromoStatus*>(
                mmap(nullptr, sizeof(HagoromoStatus), PROT_READ, MAP_SHARED, fd, 0)
                );

            if (status == MAP_FAILED) {
                statusMsg = "Failed: mmap - " + std::string(strerror(errno));
                elapsedMs = 0;
                elapsedSec = 0;
            }
            else {
                // 成功读取！
                elapsedMs = status->elapsed;
                elapsedSec = elapsedMs / 1000;

                const char* stateStr = "UNKNOWN";
                switch (status->playState) {
                case PLAYING: stateStr = "PLAYING"; break;
                case PAUSED: stateStr = "PAUSED"; break;
                case STOPPED: stateStr = "STOPPED"; break;
                default: break;
                }

                statusMsg = std::string("State: ") + stateStr +
                    " | EntryID: 0x" +
                    std::to_string(status->entryId) +
                    " | Volume: " + std::to_string(status->volume);

                munmap(status, sizeof(HagoromoStatus));
            }
            close(fd);
        }
    }

    ImGui::SameLine();
    ImGui::Checkbox("Auto Refresh", &autoRefresh);

    // 显示结果
    ImGui::Text("Status: %s", statusMsg.c_str());
    ImGui::Text("Elapsed (ms): %d", elapsedMs);
    ImGui::Text("Elapsed (sec): %d", elapsedSec);

    // 对比 Connector 的值（秒）
    if (connector != nullptr) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
            "Connector.Elapsed (sec): %d",
            connector->status.Elapsed);
        ImGui::TextColored(ImVec4(0.5f, 0.5f, 0.5f, 1.0f),
            "Difference: %d ms",
            elapsedMs - (connector->status.Elapsed * 1000));
    }

    ImGui::NewLine();
    ImGui::Separator();
    // ========== 新增结束 ==========

    // 系统信息显示
    static std::string debugInfo;
    static bool infoCollected = false;

    if (ImGui::Button(gettext("Collect System Info"), ImVec2(-1, 50))) {
        debugInfo.clear();

        debugInfo += "=== busybox free -m ===\n";
        debugInfo += RunWithOutput("busybox free -m");
        debugInfo += "=== top -n 1 -d 0 ===\n";
        debugInfo += RunWithOutput("top -n 1 -d 0");
        debugInfo += "=== /proc/modules ===\n";
        debugInfo += RunWithOutput("cat /proc/modules");
        debugInfo += "=== /proc/meminfo ===\n";
        debugInfo += RunWithOutput("cat /proc/meminfo");
        debugInfo += "=== busybox df -h ===\n";
        debugInfo += RunWithOutput("busybox df -h");
        debugInfo += "=== /proc/cpuinfo ===\n";
        debugInfo += RunWithOutput("cat /proc/cpuinfo");
        debugInfo += "=== /proc/version ===\n";
        debugInfo += RunWithOutput("cat /proc/version");
        //debugInfo += "=== /proc/stat ===\n";
        //debugInfo += RunWithOutput("cat /proc/stat");
        //debugInfo += "=== ps ===\n";
        //debugInfo += RunWithOutput("ps");
        //debugInfo += "=== dmesg ===\n";
        //debugInfo += RunWithOutput("dmesg");

        infoCollected = true;
    }

    if (infoCollected && !debugInfo.empty()) {
        ImGui::NewLine();
        ImGui::SeparatorText(gettext("System Information"));
        ImGui::TextUnformatted(debugInfo.c_str());
    }

    ImGui::EndChild();  // ← 所有内容都在滚动区域内
    ImGui::PopStyleVar(); // ScrollbarSize
}