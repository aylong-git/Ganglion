#include <filesystem>

#if defined(_WIN32) || defined(_WIN64)

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>
#include <setupapi.h>
#include <devguid.h>
#pragma comment(lib, "setupapi.lib")

#elif defined(__APPLE__)
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>
#include <CoreFoundation/CoreFoundation.h>
#endif

#include <glad/glad.h>
#include "UI.h"
#include "implot.h"
#include "Utils.h"
#include "imgui.h"
#include "imgui_impl_glfw.h"
#include "imgui_impl_opengl3.h"
#include "InputManager.h"
#include "KeyIconCatalog.h"
#include "SSVEPTargets.h"
#include "data_filter.h"
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <algorithm>
#include <chrono>
#include <thread>
#include <cmath>
#include <limits>
#include <random>
#include <sstream>
#include <fstream>
#include <iomanip>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#if defined(__APPLE__)
namespace {

std::string LowerAscii(std::string text) {
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

// The serial node sits under the CDC driver. The USB name and ids live on
// ancestors, and the key names differ between IOUSBDevice and IOUSBHostDevice.
CFTypeRef FindUsbProperty(io_registry_entry_t entry, CFStringRef key) {
    return IORegistryEntrySearchCFProperty(
        entry, kIOServicePlane, key, kCFAllocatorDefault,
        kIORegistryIterateRecursively | kIORegistryIterateParents);
}

std::string UsbString(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value = FindUsbProperty(entry, key);
    if (!value) return {};
    std::string text;
    if (CFGetTypeID(value) == CFStringGetTypeID()) {
        char buffer[512];
        if (CFStringGetCString(static_cast<CFStringRef>(value), buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
            text = buffer;
        }
    }
    CFRelease(value);
    return text;
}

int UsbNumber(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value = FindUsbProperty(entry, key);
    if (!value) return -1;
    int number = -1;
    if (CFGetTypeID(value) == CFNumberGetTypeID()) {
        CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberIntType, &number);
    }
    else if (CFGetTypeID(value) == CFStringGetTypeID()) {
        char buffer[32];
        if (CFStringGetCString(static_cast<CFStringRef>(value), buffer, sizeof(buffer), kCFStringEncodingUTF8)) {
            char* end = nullptr;
            const long parsed = std::strtol(buffer, &end, 0);
            if (end != buffer) number = static_cast<int>(parsed);
        }
    }
    CFRelease(value);
    return number;
}

int FirstUsbNumber(io_registry_entry_t entry, std::initializer_list<CFStringRef> keys) {
    for (CFStringRef key : keys) {
        const int number = UsbNumber(entry, key);
        if (number >= 0) return number;
    }
    return -1;
}

// The Ganglion dongle is a Bluegiga BLED112: vendor 0x2458, product 0x0001,
// name "Low Energy Dongle". That string does not contain "serial".
bool IsGanglionDongle(int vendorId, int productId, const std::string& namesLower) {
    if (vendorId == 0x2458 && productId == 0x0001) return true;
    if (namesLower.find("bled112") != std::string::npos) return true;
    if (namesLower.find("low energy dongle") != std::string::npos) return true;
    if (namesLower.find("bluegiga") != std::string::npos) return true;
    return false;
}

bool IsGanglionDongle(io_registry_entry_t serialClient) {
    const int vendorId = FirstUsbNumber(serialClient, { CFSTR("idVendor"), CFSTR("VendorID") });
    const int productId = FirstUsbNumber(serialClient, { CFSTR("idProduct"), CFSTR("ProductID") });
    const CFStringRef nameKeys[] = {
        CFSTR("USB Product Name"),
        CFSTR("USB Vendor Name"),
        CFSTR("Product Name"),
        CFSTR("Vendor Name")
    };
    std::string names;
    for (CFStringRef key : nameKeys) {
        const std::string part = LowerAscii(UsbString(serialClient, key));
        if (part.empty()) continue;
        if (!names.empty()) names.push_back(' ');
        names += part;
    }
    return IsGanglionDongle(vendorId, productId, names);
}

}
#endif

void UIManager::UpdateAvailablePorts() {
    availablePorts.clear();

#if defined(_WIN32) || defined(_WIN64)
    // ==================================================
    // --- WINDOWS HARDWARE SETUPAPI FILTERING ---
    // ==================================================
    HDEVINFO deviceInfoSet = SetupDiGetClassDevs(&GUID_DEVCLASS_PORTS, NULL, NULL, DIGCF_PRESENT);
    if (deviceInfoSet != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA deviceInfoData;
        deviceInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

        for (DWORD i = 0; SetupDiEnumDeviceInfo(deviceInfoSet, i, &deviceInfoData); i++) {
            char friendlyName[256] = { 0 };
            DWORD dataType;

            // Bluetooth's own "Standard Serial over Bluetooth link" ports also
            // contain "Serial". The Ganglion dongle is a USB serial device.
            char enumerator[64] = {};
            if (!SetupDiGetDeviceRegistryPropertyA(deviceInfoSet, &deviceInfoData, SPDRP_ENUMERATOR_NAME,
                &dataType, (PBYTE)enumerator, sizeof(enumerator), NULL)) {
                continue;
            }
            if (_stricmp(enumerator, "USB") != 0) continue;

            if (SetupDiGetDeviceRegistryPropertyA(deviceInfoSet, &deviceInfoData, SPDRP_FRIENDLYNAME,
                &dataType, (PBYTE)friendlyName, sizeof(friendlyName), NULL)) {
                std::string nameStr(friendlyName);
                size_t start = nameStr.find("(COM");
                size_t end = nameStr.find(")", start);
                if (start != std::string::npos && end != std::string::npos) {
                    availablePorts.push_back(nameStr.substr(start + 1, end - start - 1));
                }
            }
        }
        SetupDiDestroyDeviceInfoList(deviceInfoSet);
    }

#elif defined(__APPLE__)
    // Open /dev/cu.* (callout). /dev/tty.* waits for a carrier and stalls the connect.
    io_iterator_t iter = 0;
    CFMutableDictionaryRef matchingDict = IOServiceMatching(kIOSerialBSDServiceValue);
    if (matchingDict) {
        CFDictionarySetValue(matchingDict, CFSTR(kIOSerialBSDTypeKey), CFSTR(kIOSerialBSDAllTypes));
        if (IOServiceGetMatchingServices(0, matchingDict, &iter) == KERN_SUCCESS) {
            io_object_t device;
            while ((device = IOIteratorNext(iter))) {
                CFTypeRef pathRef = IORegistryEntryCreateCFProperty(
                    device, CFSTR(kIOCalloutDeviceKey), kCFAllocatorDefault, 0);
                if (pathRef) {
                    char pathBuf[256];
                    if (CFStringGetCString(static_cast<CFStringRef>(pathRef), pathBuf, sizeof(pathBuf), kCFStringEncodingUTF8)) {
                        const std::string pathStr(pathBuf);
                        const bool callout = pathStr.rfind("/dev/cu.", 0) == 0;
                        if (callout && IsGanglionDongle(device)
                            && std::find(availablePorts.begin(), availablePorts.end(), pathStr) == availablePorts.end()) {
                            availablePorts.push_back(pathStr);
                        }
                    }
                    CFRelease(pathRef);
                }
                IOObjectRelease(device);
            }
            IOObjectRelease(iter);
        }
    }

#else
    // ==================================================
    // --- LINUX SYSFS HARDWARE FILTERING ---
    // ==================================================
    try {
        if (::exists("/dev")) {
            for (const auto& entry : std::filesystem::directory_iterator("/dev")) {
                std::string name = entry.path().filename().string();
                if (name.find("ttyUSB") == 0 || name.find("ttyACM") == 0) {
                    // Linux exposes hardware device strings completely through the sysfs filesystem tree
                    std::ifstream productFile("/sys/class/tty/" + name + "/device/../product");
                    if (productFile.is_open()) {
                        std::string productStr;
                        std::getline(productFile, productStr);
                        if (productStr.find("serial") != std::string::npos) {
                            availablePorts.push_back(entry.path().string());
                        }
                    }
                }
            }
        }
    }
    catch (...) {}
#endif

    // SAFE UX FALLBACK: Display an explicit warning item instead of dummy default strings 
    // that would cause a hardware crash loop if clicked.
    if (availablePorts.empty()) {
        availablePorts.push_back("No Dongle Found");
    }

    // Reset index bounds safety check
    if (selectedPortIdx >= static_cast<int>(availablePorts.size())) {
        selectedPortIdx = 0;
    }
}

UIManager::UIManager() : window(nullptr) {

    std::filesystem::path defaultPath =
        std::filesystem::absolute("../../recordings").lexically_normal();

    std::snprintf(recordDirectory, sizeof(recordDirectory), "%s", defaultPath.string().c_str());

}

UIManager::~UIManager() {
    Cleanup();
}

// Color-inverted copy used to crossfade a pattern in contrast mode.
static unsigned int MakeInvertedTexture(unsigned int src) {
    if (src == 0) return 0;

    glBindTexture(GL_TEXTURE_2D, src);
    int w = 0, h = 0;
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    if (w <= 0 || h <= 0) return 0;

    std::vector<unsigned char> px(static_cast<size_t>(w) * static_cast<size_t>(h) * 4);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    for (size_t i = 0; i < px.size(); i += 4) {
        px[i] = static_cast<unsigned char>(255 - px[i]);
        px[i + 1] = static_cast<unsigned char>(255 - px[i + 1]);
        px[i + 2] = static_cast<unsigned char>(255 - px[i + 2]);
    }

    unsigned int inv = 0;
    glGenTextures(1, &inv);
    glBindTexture(GL_TEXTURE_2D, inv);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return inv;
}

bool UIManager::Initialize() {
    // 1. Initialize GLFW
    if (!glfwInit()) {
        std::cerr << "Failed to initialize GLFW\n";
        return false;
    }

    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
#ifdef __APPLE__
    glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GL_TRUE);
#endif

    // 2. Create the Window
    window = glfwCreateWindow(1280, 720, "Ganglion SSVEP", nullptr, nullptr);
    if (!window) {
        std::cerr << "Failed to create GLFW window\n";
        glfwTerminate();
        return false;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1);

    if (!gladLoadGLLoader((GLADloadproc)glfwGetProcAddress)) {
        std::cerr << "Failed to initialize GLAD!" << std::endl;
        return false;
    }

    float xscale = 1.0f, yscale = 1.0f;
    glfwGetWindowContentScale(window, &xscale, &yscale);
    float scaleFactor = (xscale + yscale) * 0.5f; // Average both axes

    // Clamp to avoid absurdly large UI on tiny screens (optional, but safe)
    if (scaleFactor < 1.0f) scaleFactor = 1.0f;
    if (scaleFactor > 3.0f) scaleFactor = 3.0f;

#ifdef __APPLE__
    // Window coordinates are already points. Content scale is only the Retina
    // pixel density (usually 2), so using it as the UI scale draws a window
    // larger than the display. Fonts stay at the design size here; the monitor
    // fit below scales them to the usable screen.
    scaleFactor = 1.0f;
#endif


    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO(); (void)io;

    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    // 4. Load Fonts
    const std::string fontPath = GetAssetPath("segoeui.ttf");
    std::vector<int> desiredSizes = { 16, 20, 24, 32, 40, 48, 60 };

    ImFontConfig fontConfig;
    fontConfig.OversampleH = 3;
    fontConfig.OversampleV = 3;

    for (int size : desiredSizes) {
        float scaledSize = (float)size * scaleFactor;

        ImFont* loadedFont = io.Fonts->AddFontFromFileTTF(fontPath.c_str(), scaledSize, &fontConfig);
        if (loadedFont != nullptr) {
            fonts[size] = loadedFont;
        }
    }
    {
        ImFontConfig keyCfg = fontConfig;
        SSVEPKeyFont = io.Fonts->AddFontFromFileTTF(
            GetAssetPath("Nunito-ExtraBold.ttf").c_str(), 32.0f * scaleFactor, &keyCfg);
        GameFont = io.Fonts->AddFontFromFileTTF(
            GetAssetPath("Nunito-ExtraBold.ttf").c_str(), 16.0f * scaleFactor, &keyCfg);
#if defined(_WIN32)
        // Nunito has the punctuation captions, but not the four short arrows.
        // Merge only U+2190..U+2193 from Segoe UI so those glyphs actually draw.
        if (SSVEPKeyFont != nullptr) {
            static const ImWchar kArrowRange[] = { 0x2190, 0x2193, 0 };
            ImFontConfig arrowCfg = keyCfg;
            arrowCfg.MergeMode = true;
            arrowCfg.PixelSnapH = true;
            char winDir[MAX_PATH] = {};
            if (GetWindowsDirectoryA(winDir, MAX_PATH) > 0) {
                const std::string arrowFont = std::string(winDir) + "\\Fonts\\segoeui.ttf";
                io.Fonts->AddFontFromFileTTF(arrowFont.c_str(), 32.0f * scaleFactor, &arrowCfg, kArrowRange);
            }
        }
#endif
    }
    if (fonts.empty()) {
        io.Fonts->AddFontDefault(); // Fallback
    }

    ImGui::GetStyle().ScaleAllSizes(scaleFactor);
#ifdef __APPLE__
    if (GLFWmonitor* monitor = glfwGetPrimaryMonitor()) {
        int areaX = 0, areaY = 0, areaW = 0, areaH = 0;
        glfwGetMonitorWorkarea(monitor, &areaX, &areaY, &areaW, &areaH);
        if (areaW > 0 && areaH > 0) {
            // Work area is the resolution you chose, minus the menu bar and Dock.
            glfwSetWindowSize(window, areaW, areaH);
            glfwSetWindowPos(window, areaX, areaY);
        }
    }
#else
    glfwSetWindowSize(window, static_cast<int>(1280.0f * scaleFactor), static_cast<int>(720.0f * scaleFactor));
#endif

    // 5. Apply Theme
    SetupCustomTheme();
    UpdateAvailablePorts();

    const std::string assetsDir = GetAssetPath("");
    headObject.InitModel(GetAssetPath("SSVEP_headmodel.obj"), assetsDir);
    macHelpTextureID = LoadComponentTexture(GetAssetPath("mac_help.jpeg").c_str());
    donglePhotoTex = LoadComponentTexture(GetAssetPath("dongle.jpg").c_str(), &donglePhotoW, &donglePhotoH);
    bleSwitchTex = LoadComponentTexture(GetAssetPath("BLE_switch.jpg").c_str(), &bleSwitchW, &bleSwitchH);
    bleBlinkTex = LoadComponentTexture(GetAssetPath("BLEBlink.jpg").c_str(), &bleBlinkW, &bleBlinkH);
    impedanceGuideTex = LoadComponentTexture(
        GetAssetPath("impedance_guide.png").c_str(), &impedanceGuideW, &impedanceGuideH);
    menuIconTex = LoadComponentTexture(GetAssetPath("menu_icon.png").c_str());
    const char* waveChannelFiles[4] = { "CH1.jpg", "CH2.jpg", "CH3.jpg", "CH4.jpg" };
    for (int i = 0; i < 4; ++i) {
        waveChannelTex[i] = LoadComponentTexture(
            GetAssetPath(waveChannelFiles[i]).c_str(), &waveChannelW[i], &waveChannelH[i]);
    }
    qrCodeTextureID = LoadComponentTexture(GetAssetPath("qr_code.png").c_str());
    qrCodeInvTextureID = MakeInvertedTexture(qrCodeTextureID);
    checkerboardTextureID = LoadComponentTexture(GetAssetPath("checkerboard.png").c_str());
    checkerboardInvTextureID = MakeInvertedTexture(checkerboardTextureID);

    m_dpiScale = scaleFactor;
    return true;
}

void UIManager::SetupCustomTheme() {
    ImGui::StyleColorsLight();
    ImGuiStyle& style = ImGui::GetStyle();

    style.WindowRounding = 0.0f;
    style.ChildRounding = 8.0f;
    style.FrameRounding = 4.0f;

    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.95f, 0.95f, 0.95f, 1.0f);
    style.Colors[ImGuiCol_ChildBg] = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    style.Colors[ImGuiCol_Border] = ImVec4(0.2f, 0.6f, 0.8f, 0.5f);
}

namespace {
int GetContainingMonitorRefresh(GLFWwindow* window);
int SwapIntervalForRefresh(int refreshHz);
}

void UIManager::Run(std::atomic<bool>& isRunning) {
    auto lastDashboardRender = std::chrono::high_resolution_clock::now();

    while (!glfwWindowShouldClose(window) && isRunning) {
        auto frameStart = std::chrono::high_resolution_clock::now();
        glfwPollEvents();

        const bool iconified = glfwGetWindowAttrib(window, GLFW_ICONIFIED) != 0;
        if (m_wasIconified && !iconified && showRecordPanel) {
            m_recenterRecordPanel = true;
        }
        m_wasIconified = iconified;

        const int hwRefresh = GetContainingMonitorRefresh(window);
        if (hwRefresh != monitorRefreshHz.load()) {
            monitorRefreshHz.store(hwRefresh);
        }
        m_swapInterval = SwapIntervalForRefresh(monitorRefreshHz.load());

        const bool hudActive = hudOverlay.IsActive();
        // Preview flicker in the dashboard is extra. While the HUD windows are
        // already stimulating, keep the dashboard on the slow path.
        const bool fastFlickerInMainWin = SSVEPTestMode || SSVEPCalibTestOpen || (SSVEPPreviewEnabled && !hudActive);

        // Dashboard UI stays near 30 Hz while HUD is up, otherwise near 60 Hz.
        // Test mode, and preview with HUD off, render every paced frame.
        const double dashIntervalMs = hudActive ? 33.3 : 16.6;
        std::chrono::duration<double, std::milli> sinceLastDash = frameStart - lastDashboardRender;
        const bool renderMainWindow = !iconified && (fastFlickerInMainWin || sinceLastDash.count() >= dashIntervalMs);

        // Advance SSVEP frame counter on every loop tick
        ++SSVEPFrame;

        if (renderMainWindow) {
            lastDashboardRender = frameStart;

            glfwMakeContextCurrent(window);
            // HUD boards own the vblank wait. A second wait here would cut the rate in half.
            glfwSwapInterval(hudActive ? 0 : m_swapInterval);

            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplGlfw_NewFrame();
            ImGui::NewFrame();

            RenderUI();

            ImGui::Render();
            int display_w, display_h;
            glfwGetFramebufferSize(window, &display_w, &display_h);
            glViewport(0, 0, display_w, display_h);
            if (SSVEPTestMode) {
                glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            }
            else {
                glClearColor(0.45f, 0.55f, 0.60f, 1.00f);
            }
            glClear(GL_COLOR_BUFFER_BIT);

            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            glfwSwapBuffers(window);
        }

        if (hudActive) {
            hudOverlay.Render(m_swapInterval, ssvepFlickerPaused.load());
        }
        SSVEPCalibration.SetRecordSeconds(SSVEPWindowDuration);
        SSVEPCalibration.Update(glfwGetTime());
        if (SSVEPCalibration.IsActive()) {
            SSVEPCalibration.Render();
        }

        // Swap interval paces the loop when the driver honors it. If a frame
        // returns much earlier than one slot of the refresh, the driver did
        // not wait, so sleep the rest. That covers machines where swap interval
        // is ignored, without adding a second wait when vsync already blocked.
        const bool pacedBySwap = hudActive || fastFlickerInMainWin;
        auto frameEnd = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double, std::milli> elapsed = frameEnd - frameStart;
        const int refresh = std::max(30, monitorRefreshHz.load());
        const double budgetMs = pacedBySwap
            ? (1000.0 * static_cast<double>(m_swapInterval) / static_cast<double>(refresh))
            : 16.0;
        if (!pacedBySwap || elapsed.count() < budgetMs * 0.5) {
            if (elapsed.count() < budgetMs) {
                std::this_thread::sleep_for(std::chrono::milliseconds(
                    static_cast<int>(budgetMs - elapsed.count())));
            }
        }
    }

    isRunning = false;
}

const char* ProPortVectorGetter(void* user_data, int idx) {
    auto* ports_vec = static_cast<std::vector<std::string>*>(user_data);

    // Safety check: ensure pointer is valid and index is in bounds
    if (!ports_vec || idx < 0 || idx >= static_cast<int>(ports_vec->size())) {
        return nullptr; // Returning null is safe; ImGui handles it gracefully
    }

    // Extract and return the raw C-string
    return (*ports_vec)[idx].c_str();
}

void DrawSSVEPScoreGraph(const SSVEPDetectSnapshot& snap);

namespace {
float ClampedBoardSizeFrac(float sizeFrac) {
    return std::clamp(sizeFrac, 0.04f, 0.30f);
}

GLFWmonitor* GetContainingMonitor(GLFWwindow* window) {
    if (!window) return glfwGetPrimaryMonitor();
    int wx = 0, wy = 0, ww = 0, wh = 0;
    glfwGetWindowPos(window, &wx, &wy);
    glfwGetWindowSize(window, &ww, &wh);
    const int cx = wx + ww / 2;
    const int cy = wy + wh / 2;
    int count = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    for (int i = 0; i < count; ++i) {
        int mx = 0, my = 0;
        glfwGetMonitorPos(monitors[i], &mx, &my);
        const GLFWvidmode* mode = glfwGetVideoMode(monitors[i]);
        if (!mode) continue;
        if (cx >= mx && cx < mx + mode->width && cy >= my && cy < my + mode->height) {
            return monitors[i];
        }
    }
    return glfwGetPrimaryMonitor();
}

void GetContainingMonitorSize(GLFWwindow* window, float* outW, float* outH) {
    float mw = 1920.0f;
    float mh = 1080.0f;
    GLFWmonitor* found = GetContainingMonitor(window);
    if (found) {
        const GLFWvidmode* mode = glfwGetVideoMode(found);
        if (mode && mode->width > 0 && mode->height > 0) {
            mw = static_cast<float>(mode->width);
            mh = static_cast<float>(mode->height);
        }
    }
    if (outW) *outW = mw;
    if (outH) *outH = mh;
}

int GetContainingMonitorRefresh(GLFWwindow* window) {
    GLFWmonitor* found = GetContainingMonitor(window);
    if (found) {
        const GLFWvidmode* mode = glfwGetVideoMode(found);
        if (mode && mode->refreshRate >= 30) return mode->refreshRate;
    }
    return 60;
}

// Largest vblank step that still presents at 60 Hz or above.
// 60 Hz -> 1, 120 Hz -> 2 (60 Hz), 165 Hz -> 2 (82.5 Hz), 240 Hz -> 4 (60 Hz).
int SwapIntervalForRefresh(int refreshHz) {
    const int hz = (refreshHz >= 30) ? refreshHz : 60;
    int interval = 1;
    while (interval < hz && hz / (interval + 1) >= 60) {
        ++interval;
    }
    return interval;
}

void EnterSSVEPTestFullscreen(GLFWwindow* window, int* x, int* y, int* w, int* h) {
    if (!window) return;
    if (glfwGetWindowAttrib(window, GLFW_MAXIMIZED)) {
        glfwRestoreWindow(window);
    }
    glfwGetWindowPos(window, x, y);
    glfwGetWindowSize(window, w, h);
    GLFWmonitor* mon = GetContainingMonitor(window);
    const GLFWvidmode* mode = mon ? glfwGetVideoMode(mon) : nullptr;
    if (mon && mode && mode->width > 0 && mode->height > 0) {
        glfwSetWindowMonitor(window, mon, 0, 0, mode->width, mode->height, mode->refreshRate);
    }
    else {
        glfwMaximizeWindow(window);
    }
}

void LeaveSSVEPTestFullscreen(GLFWwindow* window, int x, int y, int w, int h, int swapInterval) {
    if (!window) return;
    glfwSetWindowMonitor(window, nullptr, x, y, std::max(320, w), std::max(240, h), 0);
    glfwSwapInterval(swapInterval); // Restore the calculated fractional interval
}

void GenerateSSVEPTestSequence(int* seq, int* len, const bool visible[4]) {
    static std::mt19937 rng{ std::random_device{}() };
    int ids[4];
    int nVis = 0;
    for (int i = 0; i < 4; ++i) {
        if (visible && visible[i]) ids[nVis++] = i;
    }
    if (nVis <= 0) {
        *len = 0;
        return;
    }
    std::uniform_int_distribution<int> nDist(9, 12);
    std::uniform_int_distribution<int> bDist(0, nVis - 1);
    const int n = nDist(rng);
    *len = n;
    for (int i = 0; i < n; ++i) {
        seq[i] = ids[bDist(rng)];
    }
}

ImVec2 FitAspectRect(ImVec2 origin, ImVec2 size, float aspect, float pad, ImVec2* outSize) {
    const float aw = std::max(8.0f, size.x - 2.0f * pad);
    const float ah = std::max(8.0f, size.y - 2.0f * pad);
    float w = aw;
    float h = ah;
    if (aspect > 0.01f) {
        if (aw / ah > aspect) {
            h = ah;
            w = h * aspect;
        }
        else {
            w = aw;
            h = w / aspect;
        }
    }
    if (outSize) *outSize = ImVec2(w, h);
    return ImVec2(origin.x + pad + 0.5f * (aw - w), origin.y + pad + 0.5f * (ah - h));
}

void DrawSlideToggle(const char* id, bool* value, float dpi) {
    const float h = 28.0f * dpi;
    const float w = 52.0f * dpi;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    if (ImGui::InvisibleButton(id, ImVec2(w, h))) {
        *value = !(*value);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImU32 track = *value ? IM_COL32(46, 160, 67, 255) : IM_COL32(176, 176, 176, 255);
    draw->AddRectFilled(pos, ImVec2(pos.x + w, pos.y + h), track, h * 0.5f);
    const float knobR = h * 0.5f - 3.0f * dpi;
    const float knobX = *value ? (pos.x + w - h * 0.5f) : (pos.x + h * 0.5f);
    const float knobY = pos.y + h * 0.5f;
    draw->AddCircleFilled(ImVec2(knobX, knobY), knobR, IM_COL32(255, 255, 255, 255));
}

void DrawSSVEPCalibrationTitle(const char* title, bool nullBoard, ImFont* font, const ImVec4* color = nullptr)
{
    ImFont* use = font ? font : ImGui::GetFont();
    const float size = (use ? use->LegacySize : ImGui::GetFontSize()) * 1.45f;
    if (use) ImGui::PushFont(use, size);
    const ImVec2 ts = ImGui::CalcTextSize(title);
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - ts.x) * 0.5f));
    const bool tint = color != nullptr || nullBoard;
    if (color) ImGui::PushStyleColor(ImGuiCol_Text, *color);
    else if (nullBoard) ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.72f, 0.53f, 0.04f, 1.0f));
    ImGui::TextUnformatted(title);
    if (tint) ImGui::PopStyleColor();
    if (use) ImGui::PopFont();
}

struct SSVEPCalibrationSpectrum {
    int n = -1;
    int fs = 0;
    float tail = 0.0f;
    std::vector<double> freq;
    std::vector<double> power[4];
};

void BuildHannPowerSpectrum(const SSVEPCalibrationTrial& trial, SSVEPCalibrationSpectrum& out)
{
    out = {};
    out.n = static_cast<int>(trial.samples.size());
    out.fs = trial.samplingRate;
    if (!trial.samples.empty()) out.tail = trial.samples.back()[0];
    if (!trial.complete || trial.samples.size() < 32 || trial.samplingRate < 30) return;

    int n = static_cast<int>(trial.samples.size());
    if (n % 2) --n;

    for (int ch = 0; ch < 4; ++ch) {
        std::vector<double> row(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) row[static_cast<size_t>(i)] = trial.samples[static_cast<size_t>(i)][ch];
        try {
            ApplyDisplaySpectrumFilter(row.data(), n, trial.samplingRate);
            int psdLen = 0;
            auto psd = DataFilter::get_psd(
                row.data(), n, trial.samplingRate, (int)WindowOperations::HANNING, &psdLen);
            if (psdLen <= 0 || !psd.first || !psd.second) {
                delete[] psd.first;
                delete[] psd.second;
                continue;
            }
            if (out.freq.empty()) out.freq.assign(psd.second, psd.second + psdLen);
            out.power[ch].resize(static_cast<size_t>(psdLen));
            for (int i = 0; i < psdLen; ++i) {
                const double ampl = psd.first[i];
                out.power[ch][static_cast<size_t>(i)] = ampl * ampl;
            }
            delete[] psd.first;
            delete[] psd.second;
        }
        catch (const BrainFlowException&) {
            out.power[ch].clear();
        }
    }
}

const SSVEPCalibrationSpectrum& CalibrationSpectrumFor(int board, const SSVEPCalibrationTrial& trial)
{
    static SSVEPCalibrationSpectrum cache[kSSVEPBoardCount];
    if (board < 0 || board >= kSSVEPBoardCount) {
        static SSVEPCalibrationSpectrum empty;
        return empty;
    }
    SSVEPCalibrationSpectrum& slot = cache[board];
    const float tail = trial.samples.empty() ? 0.0f : trial.samples.back()[0];
    const bool same = slot.n == static_cast<int>(trial.samples.size())
        && slot.fs == trial.samplingRate
        && slot.tail == tail
        && trial.complete;
    if (!same) BuildHannPowerSpectrum(trial, slot);
    return slot;
}

float SpectrumPeakNear(const SSVEPCalibrationSpectrum& spec, float targetHz) {
    if (!(targetHz > 0.0f) || spec.freq.empty()) return 0.0f;
    int idx = 0;
    double best = 1e300;
    for (int i = 0; i < static_cast<int>(spec.freq.size()); ++i) {
        const double diff = std::fabs(spec.freq[static_cast<size_t>(i)] - static_cast<double>(targetHz));
        if (diff < best) {
            best = diff;
            idx = i;
        }
    }
    float peak = 0.0f;
    for (int ch = 0; ch < 4; ++ch) {
        if (idx < static_cast<int>(spec.power[ch].size())) {
            peak = std::max(peak, static_cast<float>(spec.power[ch][static_cast<size_t>(idx)]));
        }
    }
    return peak;
}

void EnsureCalibrationLine(CalibrationSession& session, int board, const SSVEPCalibrationTrial& trial,
    const SSVEPCalibrationSpectrum& spec, const float targetHz[4]) {
    if (SSVEPBoardIsNull(board) || !trial.complete || targetHz == nullptr) return;
    SSVEPBoardThreshold existing;
    if (session.CopySnrThreshold(board, existing)) return;
    const float peak = SpectrumPeakNear(spec, targetHz[board]);
    if (!(peak > 0.0f)) return;

    int n = static_cast<int>(trial.samples.size());
    if (n % 2) --n;
    float snr = 0.0f;
    if (n >= 32) {
        std::vector<float> column[4];
        const float* ptrs[4] = {};
        for (int ch = 0; ch < 4; ++ch) {
            column[ch].resize(static_cast<size_t>(n));
            for (int i = 0; i < n; ++i) column[ch][static_cast<size_t>(i)] = trial.samples[static_cast<size_t>(i)][ch];
            ptrs[ch] = column[ch].data();
        }
        float scores[4] = {};
        float weight[4] = {};
        session.CopyChannelWeights(weight);
        if (MeasureHarmonicSnr(ptrs, n, trial.samplingRate, targetHz, scores, weight)) snr = scores[board];
    }
    session.NoteCalibrationSnr(board, snr, peak);
}

ImVec2 ZoomFitButtonSize() {
    const float image = std::max(14.0f, ImGui::GetFrameHeight() * 0.72f);
    const ImVec2 pad(2.0f, 2.0f);
    return ImVec2(image + pad.x * 2.0f, image + pad.y * 2.0f);
}

bool DrawZoomFitButton(const char* id, const ImVec2& plotPos, const ImVec2& plotSize) {
    if (plotSize.x < 8.0f || plotSize.y < 8.0f) return false;
    static unsigned tex = 0;
    static bool tried = false;
    if (!tried) {
        tried = true;
        tex = LoadComponentTexture(GetAssetPath("zoom-to-fit.png").c_str());
    }
    const ImVec2 pad(2.0f, 2.0f);
    const ImVec2 button = ZoomFitButtonSize();
    const float image = button.x - pad.x * 2.0f;
    const float margin = 4.0f;
    const ImVec2 savedCursor = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(
        plotPos.x + plotSize.x - button.x - margin,
        plotPos.y + margin));
    ImGui::PushID(id);
    ImGui::SetNextItemAllowOverlap();
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, pad);
    bool pressed = false;
    if (tex != 0) {
        pressed = ImGui::ImageButton("##zoomfit", ImTextureRef((ImTextureID)(intptr_t)tex), ImVec2(image, image));
    }
    else {
        pressed = ImGui::SmallButton("Fit");
    }
    ImGui::PopStyleVar();
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("Zoom to fit");
    ImGui::PopID();
    ImGui::SetCursorScreenPos(savedCursor);
    ImGui::Dummy(ImVec2(0.0f, 0.0f));
    return pressed;
}

void DrawFreqEdgeArrows(float xPx, float plotTop, float plotBottom, ImU32 color)
{
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (!draw) return;
    const float len = std::clamp(ImGui::GetFontSize() * 0.40f, 5.0f, 8.0f);
    const float half = len * 0.55f;
    const float gap = 1.0f;
    draw->AddTriangleFilled(
        ImVec2(xPx, plotTop - gap),
        ImVec2(xPx - half, plotTop - gap - len),
        ImVec2(xPx + half, plotTop - gap - len),
        color);
    draw->AddTriangleFilled(
        ImVec2(xPx, plotBottom + gap),
        ImVec2(xPx - half, plotBottom + gap + len),
        ImVec2(xPx + half, plotBottom + gap + len),
        color);
}

bool DrawSSVEPCalibrationPlot(const char* id, const ImVec2& size, bool expanded, int board,
    const SSVEPCalibrationTrial& trial, CalibrationSession& session, const float targetHz[4])
{
    const SSVEPCalibrationSpectrum& spec = CalibrationSpectrumFor(board, trial);
    EnsureCalibrationLine(session, board, trial, spec, targetHz);

    SSVEPBoardThreshold threshold;
    const bool showLine = !SSVEPBoardIsNull(board)
        && session.CopySnrThreshold(board, threshold)
        && threshold.peakPower > 0.0f;
    const double lineY = showLine
        ? static_cast<double>(threshold.peakPower) * static_cast<double>(threshold.lineScale)
        : 0.0;

    double yMax = 0.0;
    const int nFreq = static_cast<int>(spec.freq.size());
    for (int ch = 0; ch < 4; ++ch) {
        const int n = std::min(nFreq, static_cast<int>(spec.power[ch].size()));
        for (int i = 0; i < n; ++i) {
            const double f = spec.freq[static_cast<size_t>(i)];
            if (f < 0.0 || f > 40.0) continue;
            yMax = std::max(yMax, spec.power[ch][static_cast<size_t>(i)]);
        }
    }
    if (showLine) yMax = std::max(yMax, lineY);
    if (yMax < 1e-12) yMax = 1.0;
    yMax *= 1.12;

    struct ZoomSlot {
        int n = -2;
        int fs = -1;
        float tail = 0.0f;
        bool previewFitted = false;
        bool expandedFitted = false;
    };
    static ZoomSlot zoomSlot[kSSVEPBoardCount];
    bool refitY = true;
    if (board >= 0 && board < kSSVEPBoardCount) {
        ZoomSlot& slot = zoomSlot[board];
        const int n = static_cast<int>(trial.samples.size());
        const float tail = trial.samples.empty() ? 0.0f : trial.samples.back()[0];
        if (slot.n != n || slot.fs != trial.samplingRate || slot.tail != tail) {
            slot.n = n;
            slot.fs = trial.samplingRate;
            slot.tail = tail;
            slot.previewFitted = false;
            slot.expandedFitted = false;
        }
        bool& fitted = expanded ? slot.expandedFitted : slot.previewFitted;
        refitY = !fitted;
    }

    ImPlotFlags flags = ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;
    if (!expanded) flags |= ImPlotFlags_NoLegend;
    if (!ImPlot::BeginPlot(id, size, flags)) return false;
    if (board >= 0 && board < kSSVEPBoardCount) {
        bool& fitted = expanded ? zoomSlot[board].expandedFitted : zoomSlot[board].previewFitted;
        fitted = true;
    }
    const ImPlotAxisFlags xFlags = ImPlotAxisFlags_Lock
        | (expanded ? ImPlotAxisFlags_None : ImPlotAxisFlags_NoDecorations);
    const ImPlotAxisFlags yFlags = expanded ? ImPlotAxisFlags_None : ImPlotAxisFlags_NoDecorations;
    ImPlot::SetupAxes(expanded ? "Frequency (Hz)" : nullptr, expanded ? "Power (\xC2\xB5V\xC2\xB2)" : nullptr, xFlags, yFlags);
    ImPlot::SetupAxisLimits(ImAxis_X1, 0.0, 40.0, ImPlotCond_Always);
    if (refitY) ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, yMax, ImPlotCond_Always);
    ImPlot::SetupAxisLimitsConstraints(ImAxis_Y1, 0.0, yMax);
    ImPlot::SetupAxisZoomConstraints(ImAxis_Y1, yMax * 1.0e-4, yMax);
    const ImVec2 plotPos = ImPlot::GetPlotPos();
    const ImVec2 plotSz = ImPlot::GetPlotSize();
    const ImVec2 fitBtn = ZoomFitButtonSize();
    const float fitMargin = 4.0f;
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float fitX0 = plotPos.x + plotSz.x - fitBtn.x - fitMargin;
    const float fitY0 = plotPos.y + fitMargin;
    const bool onFit = mouse.x >= fitX0 && mouse.x <= fitX0 + fitBtn.x
        && mouse.y >= fitY0 && mouse.y <= fitY0 + fitBtn.y;

    const ImVec4 cols[4] = {
        ImVec4(0.20f, 0.62f, 0.92f, 1.0f),
        ImVec4(0.95f, 0.55f, 0.16f, 1.0f),
        ImVec4(0.28f, 0.74f, 0.42f, 1.0f),
        ImVec4(0.78f, 0.38f, 0.74f, 1.0f)
    };
    for (int ch = 0; ch < 4; ++ch) {
        const int n = std::min(nFreq, static_cast<int>(spec.power[ch].size()));
        if (n < 2) continue;
        char label[16];
        snprintf(label, sizeof(label), "Ch %d", ch + 1);
        ImPlotSpec line;
        line.LineColor = cols[ch];
        line.LineWeight = expanded ? 1.6f : 1.2f;
        if (!expanded) line.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotLine(label, spec.freq.data(), spec.power[ch].data(), n, line);
    }

    float markX = -1.0f;
    float harmonicX = -1.0f;
    if (!SSVEPBoardIsNull(board) && targetHz != nullptr
        && board >= 0 && board < kSSVEPFlickerBoardCount) {
        const double hz = static_cast<double>(targetHz[board]);
        if (hz >= 0.0 && hz <= 40.0) markX = ImPlot::PlotToPixels(hz, 0.0).x;
        const double hz2 = hz * 2.0;
        if (hz2 >= 0.0 && hz2 <= 40.0) harmonicX = ImPlot::PlotToPixels(hz2, 0.0).x;
    }

    bool openClicked = false;
    if (showLine) {
        const ImVec4 guide(0.95f, 0.78f, 0.12f, 1.0f);
        double y = lineY;
        bool held = false;
        if (ImPlot::DragLineY(board + 1, &y, guide, expanded ? 2.5f : 2.0f, ImPlotDragToolFlags_NoFit, nullptr, nullptr, &held)) {
            y = std::max(0.0, y);
            session.SetLineScale(board, static_cast<float>(y / threshold.peakPower));
        }
        if (expanded) {
            const float shown = threshold.measuredSnr * threshold.lineScale;
            ImPlot::TagY(y, guide, "SNR %.2f", shown);
        }
        if (!expanded && !held && !onFit && ImPlot::IsPlotHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            openClicked = true;
        }
    }
    else if (!expanded && !onFit && ImPlot::IsPlotHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        openClicked = true;
    }
    ImPlot::EndPlot();
    if (markX >= 0.0f) {
        DrawFreqEdgeArrows(markX, plotPos.y, plotPos.y + plotSz.y, IM_COL32(230, 38, 38, 255));
    }
    if (harmonicX >= 0.0f) {
        DrawFreqEdgeArrows(harmonicX, plotPos.y, plotPos.y + plotSz.y, IM_COL32(242, 115, 178, 255));
    }
    if (DrawZoomFitButton(id, plotPos, plotSz) && board >= 0 && board < kSSVEPBoardCount) {
        if (expanded) zoomSlot[board].expandedFitted = false;
        else zoomSlot[board].previewFitted = false;
    }
    return openClicked;
}

int RebuildLiveTestSpectrum(const EEGPlotSnapshot& snap, SSVEPCalibrationSpectrum& spec, float boardHz)
{
    spec = {};
    spec.fs = snap.samplingRate;
    if (snap.samplingRate < 30) return 0;
    const int keep = snap.samplingRate * 5;
    const double bandLow = 3.0;
    const double bandHigh = std::max(bandLow + 2.0, static_cast<double>(boardHz) * 2.0 + 2.0);
    int built = 0;
    for (int ch = 0; ch < 4; ++ch) {
        int n = snap.liveCount[ch];
        if (n % 2) --n;
        if (n < 32) continue;
        std::vector<double> row(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) row[static_cast<size_t>(i)] = snap.liveY[ch][static_cast<size_t>(i)];
        try {
            ApplyDisplaySpectrumFilter(row.data(), n, snap.samplingRate, bandLow, bandHigh);
            int offset = 0;
            const int settle = snap.samplingRate;
            if (n > keep + settle) offset = n - keep;
            else if (n > settle + 64) offset = settle;
            if (offset % 2) --offset;
            if (offset < 0) offset = 0;
            int psdN = n - offset;
            if (psdN % 2) --psdN;
            if (psdN < 32) continue;
            int psdLen = 0;
            auto psd = DataFilter::get_psd(
                row.data() + offset, psdN, snap.samplingRate, (int)WindowOperations::HANNING, &psdLen);
            if (psdLen <= 0 || !psd.first || !psd.second) {
                delete[] psd.first;
                delete[] psd.second;
                continue;
            }
            if (spec.freq.empty()) spec.freq.assign(psd.second, psd.second + psdLen);
            spec.power[ch].resize(static_cast<size_t>(psdLen));
            for (int i = 0; i < psdLen; ++i) {
                const double ampl = psd.first[i];
                const double power = std::isfinite(ampl) ? ampl * ampl : 0.0;
                spec.power[ch][static_cast<size_t>(i)] = std::isfinite(power) ? power : 0.0;
            }
            delete[] psd.first;
            delete[] psd.second;
            ++built;
        }
        catch (const BrainFlowException&) {
            spec.power[ch].clear();
        }
    }
    spec.n = built;
    return built;
}

struct LiveTestSpectrumCache {
    SSVEPCalibrationSpectrum spec;
    int generation = 0;
    std::uint32_t detectEpoch = 0;
    float boardHz = -1.0f;
};

LiveTestSpectrumCache& TestSpectrumCache()
{
    static LiveTestSpectrumCache cache;
    return cache;
}

bool LiveTestSpectrumReady()
{
    return !TestSpectrumCache().spec.freq.empty();
}

bool g_fitLiveSpectrum = false;
bool g_fitStillSpectrum = false;

void DrawLiveTestSpectrum(const EEGPlotSnapshot& snap, const ImVec2& size, bool liveUpdate, float boardHz,
    ImVec2* outPlotPos = nullptr, ImVec2* outPlotSize = nullptr, std::uint32_t detectEpoch = 0)
{
    LiveTestSpectrumCache& cache = TestSpectrumCache();
    if (liveUpdate) {
        const bool hzChanged = std::fabs(cache.boardHz - boardHz) > 0.05f;
        const bool detected = detectEpoch != 0 && detectEpoch != cache.detectEpoch;
        if (hzChanged || detected) {
            SSVEPCalibrationSpectrum next;
            if (RebuildLiveTestSpectrum(snap, next, boardHz) > 0) {
                cache.spec = std::move(next);
                cache.boardHz = boardHz;
                cache.detectEpoch = detectEpoch;
                cache.generation++;
            }
        }
    }

    const SSVEPCalibrationSpectrum& spec = cache.spec;
    const double xMin = 3.0;
    const double xMax = std::max(xMin + 1.0, static_cast<double>(boardHz) * 2.0 + 2.0);
    double yMax = 0.0;
    const int nFreq = static_cast<int>(spec.freq.size());
    for (int ch = 0; ch < 4; ++ch) {
        const int n = std::min(nFreq, static_cast<int>(spec.power[ch].size()));
        for (int i = 0; i < n; ++i) {
            const double f = spec.freq[static_cast<size_t>(i)];
            if (f < xMin || f > xMax) continue;
            yMax = std::max(yMax, spec.power[ch][static_cast<size_t>(i)]);
        }
    }
    if (yMax < 1e-12) yMax = 1.0;
    yMax *= 1.12;

    static int fittedLive = -1;
    static int fittedStill = -1;
    int& fitted = liveUpdate ? fittedLive : fittedStill;
    bool& fitRequest = liveUpdate ? g_fitLiveSpectrum : g_fitStillSpectrum;
    if (fitRequest) {
        fitted = -1;
        fitRequest = false;
    }
    ImPlotFlags flags = ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;
    if (!liveUpdate) flags |= ImPlotFlags_NoLegend | ImPlotFlags_NoInputs;
    const ImPlotAxisFlags axisFlags = liveUpdate ? ImPlotAxisFlags_None : ImPlotAxisFlags_NoDecorations;
    if (!ImPlot::BeginPlot(liveUpdate ? "##CalibTestSpectrum" : "##CalibTestSpectrumStill", size, flags)) return;
    ImPlot::SetupAxes(liveUpdate ? "Frequency (Hz)" : nullptr, liveUpdate ? "Power (\xC2\xB5V\xC2\xB2)" : nullptr,
        ImPlotAxisFlags_Lock | axisFlags, axisFlags);
    ImPlot::SetupAxisLimits(ImAxis_X1, xMin, xMax, ImPlotCond_Always);
    if (fitted != cache.generation && nFreq > 2) {
        ImPlot::SetupAxisLimits(ImAxis_Y1, 0.0, yMax, ImPlotCond_Always);
        fitted = cache.generation;
    }
    if (liveUpdate) {
        ImPlot::SetupAxisLimitsConstraints(ImAxis_Y1, 0.0, yMax);
        ImPlot::SetupAxisZoomConstraints(ImAxis_Y1, yMax * 1.0e-4, yMax);
    }
    const ImVec2 plotPos = ImPlot::GetPlotPos();
    const ImVec2 plotSz = ImPlot::GetPlotSize();
    if (outPlotPos) *outPlotPos = plotPos;
    if (outPlotSize) *outPlotSize = plotSz;

    const ImVec4 cols[4] = {
        ImVec4(0.20f, 0.62f, 0.92f, 1.0f),
        ImVec4(0.95f, 0.55f, 0.16f, 1.0f),
        ImVec4(0.28f, 0.74f, 0.42f, 1.0f),
        ImVec4(0.78f, 0.38f, 0.74f, 1.0f)
    };
    for (int ch = 0; ch < 4; ++ch) {
        const int n = std::min(nFreq, static_cast<int>(spec.power[ch].size()));
        int i0 = 0;
        int i1 = n;
        while (i0 < i1 && spec.freq[static_cast<size_t>(i0)] < xMin) ++i0;
        while (i1 > i0 && spec.freq[static_cast<size_t>(i1 - 1)] > xMax) --i1;
        if (i1 - i0 < 2) continue;
        char label[16];
        snprintf(label, sizeof(label), "Ch %d", ch + 1);
        ImPlotSpec line;
        line.LineColor = cols[ch];
        line.LineWeight = 1.6f;
        ImPlot::PlotLine(label, spec.freq.data() + i0, spec.power[ch].data() + i0, i1 - i0, line);
    }

    float markX = -1.0f;
    float harmonicX = -1.0f;
    const double hz = static_cast<double>(boardHz);
    if (hz >= xMin && hz <= xMax) markX = ImPlot::PlotToPixels(hz, 0.0).x;
    const double hz2 = hz * 2.0;
    if (hz2 >= xMin && hz2 <= xMax) harmonicX = ImPlot::PlotToPixels(hz2, 0.0).x;
    ImPlot::EndPlot();
    if (markX >= 0.0f) {
        DrawFreqEdgeArrows(markX, plotPos.y, plotPos.y + plotSz.y, IM_COL32(230, 38, 38, 255));
    }
    if (harmonicX >= 0.0f) {
        DrawFreqEdgeArrows(harmonicX, plotPos.y, plotPos.y + plotSz.y, IM_COL32(242, 115, 178, 255));
    }
    if (liveUpdate && DrawZoomFitButton("##liveFit", plotPos, plotSz)) g_fitLiveSpectrum = true;
}

void DrawSSVEPFixation(ImDrawList* draw, ImVec2 topLeft, float side, float signal);

void DrawFlickerSquare(ImDrawList* draw, ImVec2 origin, float side, float hz, bool nullBoard,
    const SSVEPBoardLayout& layout, unsigned patternTex, unsigned patternInvTex, bool animate)
{
    const ImVec2 a = origin;
    const ImVec2 b(a.x + side, a.y + side);
    if (nullBoard) {
        draw->AddRectFilled(a, b, IM_COL32(212, 168, 55, 90));
        draw->AddRect(a, b, IM_COL32(184, 134, 11, 255), 0.0f, 0, 2.5f);
        DrawSSVEPFixation(draw, a, side, 1.0f);
        return;
    }

    const bool contrast = SSVEPPatternHasContrast(layout.patternMode) && layout.contrastMode;
    float alpha = 1.0f;
    if (animate) {
        const double screenTarget = contrast ? (static_cast<double>(hz) / 2.0) : static_cast<double>(hz);
        const double phase = std::fmod(glfwGetTime() * screenTarget, 1.0);
        alpha = (phase < 0.5) ? 1.0f : 0.0f;
        if (layout.smoothMode) {
            alpha = 0.5f - 0.5f * static_cast<float>(std::cos(2.0 * 3.14159265358979 * phase));
        }
    }
    const ImU8 aVal = static_cast<ImU8>(std::clamp(alpha, 0.0f, 1.0f) * 255.0f);
    if (SSVEPPatternHasContrast(layout.patternMode) && patternTex) {
        if (contrast && patternInvTex) {
            draw->AddImage((ImTextureID)(intptr_t)patternInvTex, a, b, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
            draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, aVal));
        }
        else {
            draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(aVal, aVal, aVal, 255));
        }
    }
    else {
        draw->AddRectFilled(a, b, IM_COL32(aVal, aVal, aVal, 255));
    }
    draw->AddRect(a, b, IM_COL32(80, 80, 80, 255));
    DrawSSVEPFixation(draw, a, side, alpha);
}

void DrawSSVEPCalibrationTab(SSVEPBoardLayout& layout, float dpi, bool connected,
    CalibrationSession& session, GLFWwindow* owner, unsigned patternTex, unsigned patternInvTex, ImFont* font,
    UIManager& ui)
{
    static int openBoard = -1;
    static bool openTest = false;
    static float testHz = 11.0f;
    static bool testNull = false;
    static bool selectedBoard[kSSVEPBoardCount] = { true, true, true, true, true };
    ui.SSVEPCalibTestOpen = false;
    const float btnW = 160.0f * dpi;
    const bool canStart = connected && !session.IsActive();

    int flicker[kSSVEPFlickerBoardCount];
    for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) flicker[i] = i;
    std::sort(flicker, flicker + kSSVEPFlickerBoardCount, [&](int a, int b) {
        if (layout.customHz[a] != layout.customHz[b]) return layout.customHz[a] < layout.customHz[b];
        return a < b;
    });
    int order[kSSVEPBoardCount];
    order[0] = kSSVEPNullBoard;
    for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) order[i + 1] = flicker[i];

    auto titleOf = [&](int board, char* buf, int n) {
        if (SSVEPBoardIsNull(board)) snprintf(buf, n, "Null");
        else snprintf(buf, n, "%.1f Hz", layout.customHz[board]);
    };

    static unsigned saveTex = 0;
    static bool saveTexTried = false;
    if (!saveTexTried) {
        saveTexTried = true;
        saveTex = LoadComponentTexture(GetAssetPath("save.png").c_str());
    }
    const ImVec2 framePad = ImGui::GetStyle().FramePadding;
    const float saveBtnH = ImGui::GetFrameHeight();
    const ImVec2 saveImage(
        std::max(8.0f, saveBtnH - framePad.y * 2.0f),
        std::max(8.0f, saveBtnH - framePad.y * 2.0f));
    const float saveBtnW = saveImage.x + framePad.x * 2.0f;
    const float saveGap = 8.0f * dpi;
    auto drawSave = [&](const char* id, bool enabled, int board, const char* tip) {
        ImGui::BeginDisabled(!enabled);
        bool pressed = false;
        if (saveTex != 0) {
            pressed = ImGui::ImageButton(id, ImTextureRef((ImTextureID)(intptr_t)saveTex), saveImage);
        }
        else {
            pressed = ImGui::Button("Save", ImVec2(saveBtnW, 0.0f));
        }
        ImGui::EndDisabled();
        if (!enabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("%s", tip);
        }
        if (pressed) {
            if (board < 0) ui.OpenCalibrationSaveMask(selectedBoard);
            else ui.OpenCalibrationSave(board);
        }
    };
    bool anySelected = false;
    bool selectedReady = true;
    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        if (!selectedBoard[i]) continue;
        anySelected = true;
        if (!session.HasTrial(i)) selectedReady = false;
    }
    const char* selectedSaveTip = !anySelected ? "Select a board first" : "Calibrate the selected boards first";

    if (openBoard >= 0) {
        char title[64];
        titleOf(openBoard, title, sizeof(title));
        DrawSSVEPCalibrationTitle(title, SSVEPBoardIsNull(openBoard), font);
        const float buttonRow = ImGui::GetFrameHeight() + 8.0f * dpi;
        const float backRow = ImGui::GetFrameHeight() + 8.0f * dpi;
        const ImVec2 plotSize(
            std::max(1.0f, ImGui::GetContentRegionAvail().x),
            std::max(80.0f, ImGui::GetContentRegionAvail().y - buttonRow - backRow));
        SSVEPCalibrationTrial openTrial;
        session.CopyTrial(openBoard, openTrial);
        DrawSSVEPCalibrationPlot("##SSVEPCalExpanded", plotSize, true, openBoard, openTrial, session, layout.customHz);

        const bool nullBoard = SSVEPBoardIsNull(openBoard);
        const float pairW = (nullBoard ? btnW : btnW * 2.0f + 8.0f * dpi) + saveGap + saveBtnW;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - pairW) * 0.5f));
        ImGui::BeginDisabled(!canStart);
        if (ImGui::Button("Calibrate", ImVec2(btnW, 0.0f))) {
            session.Start(openBoard, layout, owner, dpi, patternTex, patternInvTex);
        }
        ImGui::EndDisabled();
        if (!connected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Connect the board first");
        }
        ImGui::SameLine(0.0f, saveGap);
        drawSave("##saveOpen", session.HasTrial(openBoard), openBoard, "Calibrate this board first");
        if (!nullBoard) {
            ImGui::SameLine(0.0f, 8.0f * dpi);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.12f, 0.12f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.22f, 0.22f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.70f, 0.08f, 0.08f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            SSVEPBoardThreshold openThreshold;
            const bool canReset = session.CopySnrThreshold(openBoard, openThreshold);
            ImGui::BeginDisabled(!canReset);
            if (ImGui::Button("Reset threshold", ImVec2(btnW, 0.0f))) {
                session.ResetSnrThreshold(openBoard);
            }
            ImGui::EndDisabled();
            ImGui::PopStyleColor(4);
            if (!canReset && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Calibrate this board first");
            }
        }

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - btnW) * 0.5f));
        if (ImGui::Button("Back", ImVec2(btnW, 0.0f))) {
            openBoard = -1;
        }
        return;
    }

    if (openTest) {
        ui.SSVEPCalibTestOpen = true;
        ui.signalTabActive.store(true);
        const ImVec4 testBlue(0.12f, 0.45f, 0.95f, 1.0f);
        DrawSSVEPCalibrationTitle("Test", false, font, &testBlue);
        const float backRow = ImGui::GetFrameHeight() + 8.0f * dpi;
        const float bodyH = std::max(80.0f, ImGui::GetContentRegionAvail().y - backRow);
        const float splitGap = 12.0f * dpi;
        const float leftW = std::min(bodyH, std::max(80.0f, ImGui::GetContentRegionAvail().x * 0.42f));

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.93f, 0.93f, 0.93f, 1.0f));
        ImGui::BeginChild("##CalibTestBoard", ImVec2(leftW, bodyH), ImGuiChildFlags_Borders,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        const char* nullLabel = "Null";
        const ImVec2 nullBtnSize(
            ImGui::CalcTextSize(nullLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f,
            ImGui::GetFrameHeight());
        const float nullGap = 6.0f * dpi;
        const float controlsH = ImGui::GetFrameHeight() + 10.0f * dpi;
        const float topChrome = nullBtnSize.y + nullGap;
        const ImVec2 boardAvail = ImGui::GetContentRegionAvail();
        const float roomY = std::max(8.0f, boardAvail.y - controlsH - topChrome);
        const float side = std::max(8.0f, std::min(boardAvail.x, roomY) - 8.0f * dpi);
        const ImVec2 childOrigin = ImGui::GetCursorScreenPos();
        const ImVec2 boardOrigin(
            childOrigin.x + (boardAvail.x - side) * 0.5f,
            childOrigin.y + topChrome + std::max(0.0f, (roomY - side) * 0.5f));
        DrawFlickerSquare(ImGui::GetWindowDrawList(), boardOrigin, side, testHz, false,
            layout, patternTex, patternInvTex, !testNull);
        const ImVec2 savedCursor = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(ImVec2(
            boardOrigin.x + (side - nullBtnSize.x) * 0.5f,
            boardOrigin.y - nullGap - nullBtnSize.y));
        const bool wasNull = testNull;
        if (wasNull) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.72f, 0.53f, 0.04f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.60f, 0.08f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.62f, 0.45f, 0.03f, 1.0f));
        }
        if (ImGui::Button(nullLabel, nullBtnSize)) testNull = !testNull;
        if (wasNull) ImGui::PopStyleColor(3);
        if (ImGui::IsItemHovered()) ImGui::SetTooltip(testNull ? "Flicker the board" : "Hold the board still");
        ImGui::SetCursorScreenPos(savedCursor);
        ImGui::Dummy(ImVec2(0.0f, topChrome + roomY));
        const float inputW = 110.0f * dpi;
        const float hzLabelW = ImGui::CalcTextSize("Hz").x;
        const float rowW = inputW + ImGui::GetStyle().ItemSpacing.x + hzLabelW;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - rowW) * 0.5f));
        ImGui::SetNextItemWidth(inputW);
        ImGui::InputFloat("##TestHz", &testHz, 0.1f, 1.0f, "%.1f");
        if (testHz < 5.0f) testHz = 5.0f;
        if (testHz > 40.0f) testHz = 40.0f;
        ImGui::SameLine();
        ImGui::TextUnformatted("Hz");
        ImGui::EndChild();
        ImGui::PopStyleColor();

        ImGui::SameLine(0.0f, splitGap);
        ImGui::BeginChild("##CalibTestGraph", ImVec2(0.0f, bodyH), ImGuiChildFlags_Borders);
        EEGPlotSnapshot live;
        std::uint32_t detectEpoch = 0;
        {
            std::lock_guard<std::mutex> lock(ui.eegPlotMutex);
            live = ui.eegPlot;
            detectEpoch = ui.SSVEPDetect.epoch;
        }
        DrawLiveTestSpectrum(live, ImGui::GetContentRegionAvail(), true, testHz, nullptr, nullptr, detectEpoch);
        ImGui::EndChild();

        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - btnW) * 0.5f));
        if (ImGui::Button("Back", ImVec2(btnW, 0.0f))) {
            openTest = false;
        }
        return;
    }

    const float gap = 8.0f * dpi;
    const float plotH = 96.0f * dpi;
    const float cardW = std::max(80.0f, (ImGui::GetContentRegionAvail().x - gap * (kSSVEPBoardCount - 1)) / kSSVEPBoardCount);
    for (int row = 0; row < kSSVEPBoardCount; ++row) {
        const int board = order[row];
        ImGui::PushID(board);
        if (row > 0) ImGui::SameLine(0.0f, gap);
        ImGui::BeginChild("##SSVEPCalCard", ImVec2(cardW, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        char title[64];
        titleOf(board, title, sizeof(title));
        const ImVec2 titleOrigin = ImGui::GetCursorScreenPos();
        DrawSSVEPCalibrationTitle(title, SSVEPBoardIsNull(board), font);
        const bool titleClicked = ImGui::IsItemClicked();
        const ImVec2 afterTitle = ImGui::GetCursorScreenPos();
        ImGui::SetCursorScreenPos(titleOrigin);
        ImGui::SetNextItemAllowOverlap();
        ImGui::Checkbox("##pick", &selectedBoard[board]);
        ImGui::SetCursorScreenPos(afterTitle);
        if (titleClicked) openBoard = board;

        const ImVec2 plotSize(std::max(1.0f, ImGui::GetContentRegionAvail().x), plotH);
        SSVEPCalibrationTrial previewTrial;
        session.CopyTrial(board, previewTrial);
        if (DrawSSVEPCalibrationPlot("##SSVEPCalPreview", plotSize, false, board, previewTrial, session, layout.customHz)) {
            openBoard = board;
        }

        const float innerW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
        const float calW = std::min(btnW, std::max(1.0f, innerW - saveGap - saveBtnW));
        const float rowW = calW + saveGap + saveBtnW;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (innerW - rowW) * 0.5f));
        ImGui::BeginDisabled(!canStart);
        if (ImGui::Button("Calibrate", ImVec2(calW, 0.0f))) {
            session.Start(board, layout, owner, dpi, patternTex, patternInvTex);
        }
        ImGui::EndDisabled();
        if (!connected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::SetTooltip("Connect the board first");
        }
        ImGui::SameLine(0.0f, saveGap);
        drawSave("##save", session.HasTrial(board), board, "Calibrate this board first");
        ImGui::EndChild();
        ImGui::PopID();
    }

    const char* selectAllLabel = "Select All";
    const char* calibSelLabel = "Calibrate Selected";
    const float selectAllW = ImGui::CalcTextSize(selectAllLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f;
    const float calibSelW = std::max(btnW, ImGui::CalcTextSize(calibSelLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f);
    const float allRowW = selectAllW + saveGap + calibSelW + saveGap + saveBtnW;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - allRowW) * 0.5f));
    if (ImGui::Button(selectAllLabel, ImVec2(selectAllW, 0.0f))) {
        for (int i = 0; i < kSSVEPBoardCount; ++i) selectedBoard[i] = true;
    }
    ImGui::SameLine(0.0f, saveGap);
    ImGui::BeginDisabled(!canStart || !anySelected);
    if (ImGui::Button(calibSelLabel, ImVec2(calibSelW, 0.0f))) {
        std::vector<int> queue;
        if (selectedBoard[kSSVEPNullBoard]) queue.push_back(kSSVEPNullBoard);
        for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) {
            if (selectedBoard[flicker[i]]) queue.push_back(flicker[i]);
        }
        session.StartQueue(queue, layout, owner, dpi, patternTex, patternInvTex);
    }
    ImGui::EndDisabled();
    if (!anySelected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Select a board first");
    }
    else if (!connected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Connect the board first");
    }
    ImGui::SameLine(0.0f, saveGap);
    drawSave("##saveAll", anySelected && selectedReady, -1, selectedSaveTip);

    ImGui::Dummy(ImVec2(0.0f, 8.0f * dpi));
    const float panelH = std::max(280.0f * dpi, ImGui::GetContentRegionAvail().y);
    ImGui::BeginChild("##CalibTestPanel", ImVec2(0.0f, panelH), ImGuiChildFlags_Borders,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const ImVec4 testBlue(0.12f, 0.45f, 0.95f, 1.0f);
    DrawSSVEPCalibrationTitle("Test", false, font, &testBlue);
    ImGui::Dummy(ImVec2(0.0f, 6.0f * dpi));
    const ImVec4 plotBg = ImPlot::GetStyle().Colors[ImPlotCol_PlotBg];
    ImGui::PushStyleColor(ImGuiCol_ChildBg, plotBg);
    ImGui::BeginChild("##CalibTestPreview", ImVec2(0.0f, std::max(1.0f, ImGui::GetContentRegionAvail().y)),
        ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    const ImVec2 boxOrigin = ImGui::GetCursorScreenPos();
    const ImVec2 box = ImGui::GetContentRegionAvail();
    const float previewGap = 8.0f * dpi;
    const float previewSide = std::max(8.0f, std::min(box.y, box.x * 0.34f));
    const ImVec2 patternOrigin(
        boxOrigin.x + 4.0f * dpi,
        boxOrigin.y + std::max(0.0f, (box.y - previewSide) * 0.5f));
    DrawFlickerSquare(ImGui::GetWindowDrawList(), patternOrigin, previewSide, 0.0f, false,
        layout, patternTex, patternInvTex, false);
    const float plotX = patternOrigin.x + previewSide + previewGap;
    const float plotW = std::max(1.0f, boxOrigin.x + box.x - plotX);
    if (!LiveTestSpectrumReady()) ui.signalTabActive.store(true);
    EEGPlotSnapshot still;
    std::uint32_t detectEpoch = 0;
    if (!LiveTestSpectrumReady()) {
        std::lock_guard<std::mutex> lock(ui.eegPlotMutex);
        still = ui.eegPlot;
        detectEpoch = ui.SSVEPDetect.epoch;
    }
    ImGui::SetCursorScreenPos(ImVec2(plotX, boxOrigin.y));
    ImVec2 stillPlotPos(0.0f, 0.0f);
    ImVec2 stillPlotSize(0.0f, 0.0f);
    const bool previewLive = !LiveTestSpectrumReady();
    DrawLiveTestSpectrum(still, ImVec2(plotW, box.y), previewLive, testHz, &stillPlotPos, &stillPlotSize, detectEpoch);
    ImGui::SetCursorScreenPos(boxOrigin);
    if (ImGui::InvisibleButton("##openCalibTest", box)) openTest = true;
    if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (!previewLive && DrawZoomFitButton("##stillFit", stillPlotPos, stillPlotSize)) g_fitStillSpectrum = true;
    ImGui::EndChild();
    ImGui::PopStyleColor();
    ImGui::EndChild();
}

void DrawSSVEPFixation(ImDrawList* draw, ImVec2 topLeft, float side, float signal)
{
    const float radius = side * kSSVEPFixationDiameterFrac * 0.5f;
    if (!draw || radius < 0.75f) return;

    const ImVec2 center(topLeft.x + side * 0.5f, topLeft.y + side * 0.5f);
    // Hard swap at the board rate. Blending the two colors would turn the center purple.
    const bool normal = signal >= 0.5f;
    const ImU32 red = IM_COL32(255, 0, 0, 255);
    const ImU32 blue = IM_COL32(0, 0, 255, 255);
    const ImU32 outer = normal ? blue : red;
    const ImU32 inner = normal ? red : blue;
    const float innerRadius = radius * 0.5f;
    constexpr int kSegments = 24;
    const float thickness = std::max(1.0f, radius * 0.12f);
    const float outerStroke = radius - thickness * 0.5f;
    const ImU32 line = IM_COL32(0, 0, 0, 255);
    const ImDrawListFlags flags = draw->Flags;
    draw->Flags = flags & ~ImDrawListFlags_AntiAliasedFill;
    draw->AddCircleFilled(center, radius, outer, kSegments);
    draw->AddCircleFilled(center, innerRadius, inner, kSegments);
    draw->Flags = flags;
    draw->AddCircle(center, outerStroke, line, kSegments, thickness);
    draw->AddCircle(center, innerRadius, line, kSegments, thickness);
    draw->AddLine(ImVec2(center.x - outerStroke, center.y), ImVec2(center.x - innerRadius, center.y), line, thickness);
    draw->AddLine(ImVec2(center.x + innerRadius, center.y), ImVec2(center.x + outerStroke, center.y), line, thickness);
    draw->AddLine(ImVec2(center.x, center.y - outerStroke), ImVec2(center.x, center.y - innerRadius), line, thickness);
    draw->AddLine(ImVec2(center.x, center.y + innerRadius), ImVec2(center.x, center.y + outerStroke), line, thickness);
}

void DrawMonitorChrome(ImDrawList* draw, ImVec2 bezelMin, ImVec2 bezelMax, float dpi) {
    if (!draw) return;

    const float bezelW = bezelMax.x - bezelMin.x;
    const float neckW = std::max(18.0f * dpi, bezelW * 0.07f);
    const float neckH = 16.0f * dpi;
    const float baseW = std::max(neckW * 2.6f, bezelW * 0.26f);
    const float baseH = 10.0f * dpi;
    const float cx = 0.5f * (bezelMin.x + bezelMax.x);
    const float round = 10.0f * dpi;
    const ImU32 body = IM_COL32(46, 50, 56, 255);
    const ImU32 bodyEdge = IM_COL32(24, 26, 30, 255);
    const ImU32 stand = IM_COL32(68, 72, 78, 255);

    draw->AddRectFilled(bezelMin, bezelMax, body, round);
    draw->AddRect(bezelMin, bezelMax, bodyEdge, round, 0, 1.6f * dpi);

    const ImVec2 neckMin(cx - neckW * 0.5f, bezelMax.y - 1.0f * dpi);
    const ImVec2 neckMax(cx + neckW * 0.5f, bezelMax.y + neckH);
    draw->AddRectFilled(neckMin, neckMax, stand, 2.0f * dpi);

    const ImVec2 baseMin(cx - baseW * 0.5f, neckMax.y - 1.0f * dpi);
    const ImVec2 baseMax(cx + baseW * 0.5f, neckMax.y + baseH);
    draw->AddRectFilled(baseMin, baseMax, stand, baseH * 0.5f);
    draw->AddRect(baseMin, baseMax, bodyEdge, baseH * 0.5f, 0, 1.2f * dpi);

    draw->AddCircleFilled(
        ImVec2(cx, bezelMax.y - 5.5f * dpi),
        2.3f * dpi,
        IM_COL32(72, 196, 112, 255));
}

void EnsureSSVEPBoardLayout(SSVEPBoardLayout& layout, bool& layoutInit, float monitorW, float monitorH, float dpi) {
    if (layoutInit) return;
    if (monitorW < 8.0f) monitorW = 1920.0f;
    if (monitorH < 8.0f) monitorH = 1080.0f;

    const float insetX = 8.0f * dpi / monitorW;
    const float insetY = 8.0f * dpi / monitorH;
    const float iconGap = 6.0f * dpi;
    // Same long-key aspect the Boards preview uses when the art size is unknown.
    const float lw = 388.0f;
    const float lh = 244.0f;

    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        layout.sizeFrac[i] = ClampedBoardSizeFrac(layout.sizeFrac[i]);
        const float side = std::max(8.0f, monitorW * layout.sizeFrac[i]);
        float dw = 0.0f, dh = 0.0f;
        KeyIconCatalog::DisplaySize(lw, lh, side, lw, lh, dw, dh);
        const float footprint = SSVEPBoardIsNull(i) ? side : (side + iconGap + dh);
        const float footprintY = footprint / monitorH;
        const float sideX = side / monitorW;
        if (i == 0) {
            layout.nx[i] = insetX;
            layout.ny[i] = insetY;
        }
        else if (i == 1) {
            layout.nx[i] = 1.0f - insetX - sideX;
            layout.ny[i] = insetY;
        }
        else if (i == 2) {
            layout.nx[i] = insetX;
            layout.ny[i] = 1.0f - insetY - footprintY;
        }
        else if (i == 3) {
            layout.nx[i] = 1.0f - insetX - sideX;
            layout.ny[i] = 1.0f - insetY - footprintY;
        }
        else {
            layout.nx[i] = 0.5f * (1.0f - sideX);
            layout.ny[i] = 1.0f - insetY - footprintY;
        }
    }
    layoutInit = true;
}

void DrawSSVEPPreviewBoards(ImVec2 origin, ImVec2 size, bool previewOn, float dpi, ImFont* keyFont,
    SSVEPBoardLayout* layout, bool* layoutInit, float monitorW, float monitorH,
    int refreshHz, std::uint64_t frame, unsigned int patternTex, unsigned int patternInvTex,
    bool holdStill) {
    if (size.x < 8.0f || size.y < 8.0f || !layout || !layoutInit) return;

    const float monitorPad = 10.0f * dpi;
    const float monitorAspect = (monitorH > 0.01f) ? (monitorW / monitorH) : (16.0f / 9.0f);
    const float bezel = 16.0f * dpi;
    const float neckH = 16.0f * dpi;
    const float baseH = 10.0f * dpi;
    const float standH = neckH + baseH;
    const float availW = std::max(8.0f, size.x - 2.0f * monitorPad);
    const float availH = std::max(8.0f, size.y - 2.0f * monitorPad);
    float screenW = std::max(8.0f, availW - 2.0f * bezel);
    float screenH = screenW / monitorAspect;
    if (screenH + 2.0f * bezel + standH > availH) {
        screenH = std::max(8.0f, availH - 2.0f * bezel - standH);
        screenW = screenH * monitorAspect;
    }
    const float outerW = screenW + 2.0f * bezel;
    const float outerH = screenH + 2.0f * bezel + standH;
    const float outerX = origin.x + 0.5f * (size.x - outerW);
    const float outerY = origin.y + 0.5f * (size.y - outerH);
    const ImVec2 bezelMin(outerX, outerY);
    const ImVec2 bezelMax(outerX + outerW, outerY + screenH + 2.0f * bezel);
    ImVec2 monSize(screenW, screenH);
    const ImVec2 monOrigin(outerX + bezel, outerY + bezel);

    const float inset = 8.0f * dpi;
    const float iconGap = 6.0f * dpi;

    struct KeyArt {
        unsigned tex = 0;
        int w = 0;
        int h = 0;
    };
    static KeyArt artShort, artLong, artMouse[3];
    static bool texTried = false;
    if (!texTried) {
        texTried = true;
        artShort.tex = LoadComponentTexture(GetAssetPath("keys/shortkey.png").c_str(), &artShort.w, &artShort.h);
        artLong.tex = LoadComponentTexture(GetAssetPath("keys/longkey.png").c_str(), &artLong.w, &artLong.h);
        artMouse[0].tex = LoadComponentTexture(GetAssetPath("keys/mouse_1.png").c_str(), &artMouse[0].w, &artMouse[0].h);
        artMouse[1].tex = LoadComponentTexture(GetAssetPath("keys/mouse_2.png").c_str(), &artMouse[1].w, &artMouse[1].h);
        artMouse[2].tex = LoadComponentTexture(GetAssetPath("keys/mouse_3.png").c_str(), &artMouse[2].w, &artMouse[2].h);
    }

    const float lw = (artLong.w > 0) ? static_cast<float>(artLong.w) : 388.0f;
    const float lh = (artLong.h > 0) ? static_cast<float>(artLong.h) : 244.0f;

    float sides[kSSVEPBoardCount];
    float footprints[kSSVEPBoardCount];
    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        layout->sizeFrac[i] = ClampedBoardSizeFrac(layout->sizeFrac[i]);
        sides[i] = std::max(8.0f, monSize.x * layout->sizeFrac[i]);
        float dw = 0.0f, dh = 0.0f;
        KeyIconCatalog::DisplaySize(lw, lh, sides[i], lw, lh, dw, dh);
        footprints[i] = SSVEPBoardIsNull(i) ? sides[i] : (sides[i] + iconGap + dh);
    }

    if (!*layoutInit) {
        EnsureSSVEPBoardLayout(*layout, *layoutInit, monitorW, monitorH, dpi);
    }

    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->PushClipRect(origin, ImVec2(origin.x + size.x, origin.y + size.y), true);

    const ImVec2 monMax(monOrigin.x + monSize.x, monOrigin.y + monSize.y);
    DrawMonitorChrome(draw, bezelMin, bezelMax, dpi);
    draw->AddRectFilled(monOrigin, monMax, IM_COL32(248, 248, 248, 255));
    draw->AddRect(monOrigin, monMax, IM_COL32(18, 18, 18, 255), 0.0f, 0, 1.5f * dpi);

    ImVec2 corners[kSSVEPBoardCount];
    const ImVec2 backupCursorPos = ImGui::GetCursorPos();
    const float xMin = monOrigin.x;
    const float yMin = monOrigin.y;
    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        const float xMax = monOrigin.x + std::max(0.0f, monSize.x - sides[i]);
        const float yMax = monOrigin.y + std::max(0.0f, monSize.y - footprints[i]);
        float x = monOrigin.x + layout->nx[i] * monSize.x;
        float y = monOrigin.y + layout->ny[i] * monSize.y;
        x = std::clamp(x, xMin, xMax);
        y = std::clamp(y, yMin, yMax);

        ImGui::SetCursorScreenPos(ImVec2(x, y));
        ImGui::PushID(100 + i);
        ImGui::SetNextItemAllowOverlap();
        ImGui::InvisibleButton("##SSVEPBoardDrag", ImVec2(sides[i], sides[i]));
        if (ImGui::IsItemHovered() || ImGui::IsItemActive()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
            x += ImGui::GetIO().MouseDelta.x;
            y += ImGui::GetIO().MouseDelta.y;
            x = std::clamp(x, xMin, xMax);
            y = std::clamp(y, yMin, yMax);
        }
        ImGui::PopID();

        layout->nx[i] = (monSize.x > 0.01f) ? ((x - monOrigin.x) / monSize.x) : 0.0f;
        layout->ny[i] = (monSize.y > 0.01f) ? ((y - monOrigin.y) / monSize.y) : 0.0f;
        corners[i] = ImVec2(x, y);
    }
    ImGui::SetCursorPos(backupCursorPos);

    auto drawVisButton = [&](int i) {
        const float btnW = 56.0f * dpi;
        const float btnH = ImGui::GetFrameHeight();
        const float gap = 4.0f * dpi;
        const bool towardRight = layout->nx[i] < 0.5f;
        float hx = towardRight ? (corners[i].x + sides[i] + gap) : (corners[i].x - btnW - gap);
        float hy = corners[i].y;
        hx = std::clamp(hx, monOrigin.x, monOrigin.x + std::max(0.0f, monSize.x - btnW));
        hy = std::clamp(hy, monOrigin.y, monOrigin.y + std::max(0.0f, monSize.y - btnH));
        ImGui::SetCursorScreenPos(ImVec2(hx, hy));
        ImGui::PushID(200 + i);
        const bool vis = layout->visible[i];
        if (vis) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.45f, 0.72f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.25f, 0.55f, 0.82f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.14f, 0.36f, 0.60f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        else {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.40f, 0.40f, 0.40f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.50f, 0.50f, 0.50f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.32f, 0.32f, 0.32f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::Button(vis ? "Hide" : "Show", ImVec2(btnW, btnH))) {
            layout->visible[i] = !layout->visible[i];
        }
        ImGui::PopStyleColor(4);
        ImGui::PopID();
    };

    auto resizeBoard = [&](int i) {
        const float grip = std::clamp(16.0f * dpi, 12.0f, std::max(12.0f, sides[i] * 0.30f));
        const float iconK = (lw > 1.0f) ? (0.5f * lh / lw) : 0.3f;
        
        // Loop over 4 corners: 0=Top-Left, 1=Top-Right, 2=Bottom-Left, 3=Bottom-Right
        for (int c = 0; c < 4; ++c) {
            ImVec2 gripPos;
            ImGuiMouseCursor cursor;
            
            if (c == 0) { // Top-Left
                gripPos = ImVec2(corners[i].x, corners[i].y);
                cursor = ImGuiMouseCursor_ResizeNWSE;
            } else if (c == 1) { // Top-Right
                gripPos = ImVec2(corners[i].x + sides[i] - grip, corners[i].y);
                cursor = ImGuiMouseCursor_ResizeNESW;
            } else if (c == 2) { // Bottom-Left
                gripPos = ImVec2(corners[i].x, corners[i].y + sides[i] - grip);
                cursor = ImGuiMouseCursor_ResizeNESW;
            } else { // Bottom-Right
                gripPos = ImVec2(corners[i].x + sides[i] - grip, corners[i].y + sides[i] - grip);
                cursor = ImGuiMouseCursor_ResizeNWSE;
            }
            
            ImGui::SetCursorScreenPos(gripPos);
            ImGui::PushID(3000 + i * 4 + c);
            ImGui::SetNextItemAllowOverlap();
            ImGui::InvisibleButton("##SSVEPBoardResize", ImVec2(grip, grip));
            
            const bool hot = ImGui::IsItemHovered() || ImGui::IsItemActive();
            if (hot) ImGui::SetMouseCursor(cursor);
            
            if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left)) {
                const ImVec2 mp = ImGui::GetIO().MousePos;
                float proposed = sides[i];
                float maxAllowed = monSize.x * 0.30f; // Global max size constraint
                
                // Calculate proposed size and dynamic constraints based on the opposite anchor corner
                if (c == 0) { // Dragging Top-Left, anchored at Bottom-Right
                    float brX = corners[i].x + sides[i];
                    float brY = corners[i].y + sides[i];
                    proposed = std::max(brX - mp.x, brY - mp.y);
                    maxAllowed = std::min(maxAllowed, brX - monOrigin.x);
                    maxAllowed = std::min(maxAllowed, brY - monOrigin.y);
                    if (!SSVEPBoardIsNull(i)) {
                        maxAllowed = std::min(maxAllowed, std::max(8.0f, (monOrigin.y + monSize.y - brY - iconGap) / iconK));
                    }
                } else if (c == 1) { // Dragging Top-Right, anchored at Bottom-Left
                    float blX = corners[i].x;
                    float blY = corners[i].y + sides[i];
                    proposed = std::max(mp.x - blX, blY - mp.y);
                    maxAllowed = std::min(maxAllowed, (monOrigin.x + monSize.x) - blX);
                    maxAllowed = std::min(maxAllowed, blY - monOrigin.y);
                    if (!SSVEPBoardIsNull(i)) {
                        maxAllowed = std::min(maxAllowed, std::max(8.0f, (monOrigin.y + monSize.y - blY - iconGap) / iconK));
                    }
                } else if (c == 2) { // Dragging Bottom-Left, anchored at Top-Right
                    float trX = corners[i].x + sides[i];
                    float trY = corners[i].y;
                    proposed = std::max(trX - mp.x, mp.y - trY);
                    maxAllowed = std::min(maxAllowed, trX - monOrigin.x);
                    if (!SSVEPBoardIsNull(i)) {
                        maxAllowed = std::min(maxAllowed, std::max(8.0f, (monOrigin.y + monSize.y - trY - iconGap) / (1.0f + iconK)));
                    }
                } else { // Dragging Bottom-Right, anchored at Top-Left
                    float tlX = corners[i].x;
                    float tlY = corners[i].y;
                    proposed = std::max(mp.x - tlX, mp.y - tlY);
                    maxAllowed = std::min(maxAllowed, (monOrigin.x + monSize.x) - tlX);
                    if (!SSVEPBoardIsNull(i)) {
                        maxAllowed = std::min(maxAllowed, std::max(8.0f, (monOrigin.y + monSize.y - tlY - iconGap) / (1.0f + iconK)));
                    }
                }
                
                const float minSide = std::min(maxAllowed, std::max(8.0f, monSize.x * 0.04f));
                float newSide = std::clamp(proposed, minSide, maxAllowed);
                
                // Shift the top-left X/Y coordinates depending on which way the box grew
                if (c == 0) {
                    corners[i].x += (sides[i] - newSide);
                    corners[i].y += (sides[i] - newSide);
                } else if (c == 1) {
                    corners[i].y += (sides[i] - newSide);
                } else if (c == 2) {
                    corners[i].x += (sides[i] - newSide);
                }
                
                // Apply final layout updates
                sides[i] = newSide;
                layout->sizeFrac[i] = (monSize.x > 0.01f) ? (newSide / monSize.x) : kSSVEPDefaultSizeFrac;
                layout->nx[i] = (monSize.x > 0.01f) ? ((corners[i].x - monOrigin.x) / monSize.x) : 0.0f;
                layout->ny[i] = (monSize.y > 0.01f) ? ((corners[i].y - monOrigin.y) / monSize.y) : 0.0f;
            }
            ImGui::PopID();
            
            // Draw visual triangle grips for each respective corner
            ImVec2 tip, p1, p2;
            if (c == 0) { // Top-Left Grip
                tip = ImVec2(corners[i].x, corners[i].y);
                p1 = ImVec2(tip.x + grip, tip.y);
                p2 = ImVec2(tip.x, tip.y + grip);
            } else if (c == 1) { // Top-Right Grip
                tip = ImVec2(corners[i].x + sides[i], corners[i].y);
                p1 = ImVec2(tip.x - grip, tip.y);
                p2 = ImVec2(tip.x, tip.y + grip);
            } else if (c == 2) { // Bottom-Left Grip
                tip = ImVec2(corners[i].x, corners[i].y + sides[i]);
                p1 = ImVec2(tip.x + grip, tip.y);
                p2 = ImVec2(tip.x, tip.y - grip);
            } else { // Bottom-Right Grip
                tip = ImVec2(corners[i].x + sides[i], corners[i].y + sides[i]);
                p1 = ImVec2(tip.x - grip, tip.y);
                p2 = ImVec2(tip.x, tip.y - grip);
            }
            
            draw->AddTriangleFilled(tip, p1, p2, hot ? IM_COL32(255, 210, 70, 240) : IM_COL32(24, 24, 24, 220));
            const float stroke = std::max(1.0f, 1.5f * dpi);
            draw->AddLine(p1, tip, IM_COL32(255, 255, 255, 235), stroke);
            draw->AddLine(tip, p2, IM_COL32(255, 255, 255, 235), stroke);
        }
    };

    if (previewOn) {

        double timeNow = glfwGetTime();

        for (int i = 0; i < kSSVEPBoardCount; ++i) {
            const ImVec2 a = corners[i];
            const ImVec2 b = ImVec2(a.x + sides[i], a.y + sides[i]);
            const bool nullBoard = SSVEPBoardIsNull(i);
            const ImU32 nullFill = IM_COL32(212, 168, 55, 90);
            const ImU32 nullEdge = IM_COL32(184, 134, 11, 255);
            if (!layout->visible[i]) {
                if (nullBoard) {
                    draw->AddRectFilled(a, b, IM_COL32(212, 168, 55, 40));
                    draw->AddRect(a, b, nullEdge, 0.0f, 0, 2.5f * dpi);
                }
                else {
                    draw->AddRect(a, b, IM_COL32(160, 160, 160, 160), 0.0f, 0, 1.5f * dpi);
                }
                continue;
            }

            const bool contrast = !nullBoard && SSVEPPatternHasContrast(layout->patternMode) && layout->contrastMode;
            double screenTarget = 0.0;
            double phase = 0.0;
            float alpha = 1.0f;
            if (!nullBoard && !holdStill) {
                screenTarget = contrast ? (static_cast<double>(layout->customHz[i]) / 2.0) : static_cast<double>(layout->customHz[i]);
                phase = std::fmod(timeNow * screenTarget, 1.0);
                const bool on = phase < 0.5;
                alpha = on ? 1.0f : 0.0f;
                if (layout->smoothMode) {
                    alpha = 0.5f - 0.5f * static_cast<float>(std::cos(2.0 * 3.14159265358979 * phase));
                }
            }

            if (nullBoard) {
                draw->AddRectFilled(a, b, nullFill);
            }

            ImU8 aVal = static_cast<ImU8>(alpha * 255.0f);

            // 3. Texture / Contrast Reversal Drawing
            if (SSVEPPatternHasContrast(layout->patternMode) && patternTex) {
                if (contrast && patternInvTex) {
                    const ImU8 mixA = aVal;
                    // Opaque inverse underneath, normal image on top. That is a
                    // true blend, so a white square stays white instead of gray.
                    draw->AddImage((ImTextureID)(intptr_t)patternInvTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(255, 255, 255, 255));
                    draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(255, 255, 255, mixA));
                } else {
                    draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(aVal, aVal, aVal, 255));
                }
            } else {
                draw->AddRectFilled(a, b, IM_COL32(aVal, aVal, aVal, 255));
            }
            draw->AddRect(a, b, nullBoard ? nullEdge : IM_COL32(80, 80, 80, 255), 0.0f, 0, nullBoard ? 2.5f * dpi : 1.0f);
            DrawSSVEPFixation(draw, a, sides[i], alpha);
        }

        auto& inputMgr = InputManager::GetInstance();
        for (int i = 0; i < kSSVEPBoardCount; ++i) {
            if (!layout->visible[i] || SSVEPBoardIsNull(i)) continue;
            const ImGuiKey key = inputMgr.GetKey(i);
            const auto kind = KeyIconCatalog::KindFor(key);
            const KeyArt* art = nullptr;
            switch (kind) {
            case KeyIconCatalog::Kind::ShortKey:    art = &artShort; break;
            case KeyIconCatalog::Kind::LongKey:     art = &artLong; break;
            case KeyIconCatalog::Kind::MouseLeft:   art = &artMouse[0]; break;
            case KeyIconCatalog::Kind::MouseRight:  art = &artMouse[1]; break;
            case KeyIconCatalog::Kind::MouseMiddle: art = &artMouse[2]; break;
            default: break;
            }
            if (!art || !art->tex || art->w <= 0) continue;

            float dw = 0.0f, dh = 0.0f;
            KeyIconCatalog::DisplaySize(
                static_cast<float>(art->w), static_cast<float>(art->h), sides[i], lw, lh, dw, dh);
            const float dx = corners[i].x + 0.5f * (sides[i] - dw);
            const float dy = corners[i].y + sides[i] + iconGap;
            draw->AddImage(ImTextureRef((ImTextureID)(intptr_t)art->tex), ImVec2(dx, dy), ImVec2(dx + dw, dy + dh));

            const std::string caption = KeyIconCatalog::Caption(key);
            if (!caption.empty()) {
                const bool longKey = (kind == KeyIconCatalog::Kind::LongKey);
                const float maxW = dw * (longKey ? 0.62f : 0.50f);
                const float maxH = dh * (longKey ? 0.22f : 0.34f);
                float fontSize = maxH;
                ImFont* font = keyFont ? keyFont : ImGui::GetFont();
                ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, caption.c_str());
                if (ts.x > maxW && ts.x > 1.0f) {
                    fontSize *= maxW / ts.x;
                    ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, caption.c_str());
                }
                const ImVec2 tp(
                    dx + 0.5f * dw - 0.5f * ts.x,
                    dy + dh * 0.38f - 0.5f * ts.y);
                draw->AddText(font, fontSize, tp, IM_COL32(26, 26, 26, 255), caption.c_str());
            }
        }
        for (int i = 0; i < kSSVEPBoardCount; ++i) drawVisButton(i);
        for (int i = 0; i < kSSVEPBoardCount; ++i) resizeBoard(i);
        ImGui::SetCursorPos(backupCursorPos);
        draw->PopClipRect();
        return;
    }

    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        const ImVec2 a = corners[i];
        const ImVec2 b = ImVec2(a.x + sides[i], a.y + sides[i]);
        if (SSVEPBoardIsNull(i)) {
            draw->AddRectFilled(a, b, IM_COL32(212, 168, 55, layout->visible[i] ? 110 : 50));
            draw->AddRect(a, b, IM_COL32(184, 134, 11, layout->visible[i] ? 255 : 160), 0.0f, 0, 2.5f * dpi);
        }
        else {
            const ImU32 col = layout->visible[i] ? IM_COL32(180, 180, 180, 255) : IM_COL32(140, 140, 140, 140);
            draw->AddRect(a, b, col);
        }
    }
    draw->PopClipRect();

    auto& inputMgr = InputManager::GetInstance();
    inputMgr.Update();

    const float btnW = 45.0f * dpi;
    const float btnH = ImGui::GetFrameHeight();
    const float inputW = 36.0f * dpi;

    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        const ImVec2 center = ImVec2(corners[i].x + sides[i] * 0.5f, corners[i].y + sides[i] * 0.5f);
        ImGui::PushID(i);
        if (SSVEPBoardIsNull(i)) {
            const char* nullLabel = "Null";
            const ImVec2 labelSize = ImGui::CalcTextSize(nullLabel);
            const ImVec2 labelPos(center.x - labelSize.x * 0.5f, center.y - labelSize.y * 0.5f);
            ImGui::GetWindowDrawList()->AddText(labelPos, IM_COL32(92, 64, 8, 255), nullLabel);
            ImGui::PopID();
            drawVisButton(i);
            continue;
        }
        ImGui::SetCursorScreenPos(ImVec2(center.x - btnW * 0.5f, center.y - btnH * 0.5f));

        const bool thisBinding = (inputMgr.GetBindingBoard() == i);
        const bool otherBinding = inputMgr.IsBinding() && !thisBinding;

        if (thisBinding) {
            ImGui::BeginDisabled();
            ImGui::Button("...", ImVec2(btnW, btnH));
            ImGui::EndDisabled();
        }
        else {
            if (otherBinding) ImGui::BeginDisabled();
            if (ImGui::Button("Set", ImVec2(btnW, btnH))) {
                OSInputSimulator::ReleaseAllKey();
                inputMgr.StartBinding(i);
            }
            if (otherBinding) ImGui::EndDisabled();
        }

        std::string keyLabel = thisBinding ? "..." : inputMgr.GetKeyName(i);
        char keyBuf[64];
        snprintf(keyBuf, sizeof(keyBuf), "Key: %s", keyLabel.c_str());
        const ImVec2 keySize = ImGui::CalcTextSize(keyBuf);
        const ImVec2 keyPos = ImVec2(center.x - keySize.x * 0.5f, center.y + btnH * 0.5f + 2.0f * dpi);
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(keyPos.x - 3.0f * dpi, keyPos.y - 1.0f * dpi),
            ImVec2(keyPos.x + keySize.x + 3.0f * dpi, keyPos.y + keySize.y + 1.0f * dpi),
            IM_COL32(255, 255, 255, 210), 3.0f * dpi);
        ImGui::SetCursorScreenPos(keyPos);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(20, 20, 20, 255));
        ImGui::TextUnformatted(keyBuf);
        ImGui::PopStyleColor();

        char freqLabelBuf[32];
        snprintf(freqLabelBuf, sizeof(freqLabelBuf), "Freq: ");
        const ImVec2 freqLabelSize = ImGui::CalcTextSize(freqLabelBuf);
        const ImVec2 hzSize = ImGui::CalcTextSize(" Hz");

        const float totalBlockW = freqLabelSize.x + inputW + hzSize.x + 4.0f * dpi;
        
        // Position frequency input directly below the key label
        const ImVec2 freqPos = ImVec2(
            corners[i].x + (sides[i] - totalBlockW) * 0.5f, // Centered horizontally with the box
            corners[i].y + sides[i] + 8.0f * dpi            // Bottom edge + 8px scaled margin
        );
            
        // Draw background for frequency input 
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(freqPos.x - 4.0f * dpi, freqPos.y - 2.0f * dpi),
            ImVec2(freqPos.x + totalBlockW + 4.0f * dpi, freqPos.y + ImGui::GetFrameHeight() + 2.0f * dpi),
            IM_COL32(255, 255, 255, 210), 3.0f * dpi);

        ImGui::SetCursorScreenPos(freqPos);
        ImGui::AlignTextToFramePadding();
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(20, 20, 20, 255));
        ImGui::TextUnformatted(freqLabelBuf);
        ImGui::PopStyleColor();
        ImGui::SameLine(0, 0);
        
        // Apply the narrower width
        ImGui::SetNextItemWidth(inputW);
        if (ImGui::InputFloat("##freqInput", &layout->customHz[i], 0.0f, 0.0f, "%.1f", ImGuiInputTextFlags_CharsDecimal)
            || !ImGui::IsItemActive()) {
            layout->customHz[i] = std::clamp(layout->customHz[i], 5.0f, 40.0f);
        }
        
        ImGui::SameLine(0, 4.0f * dpi);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(20, 20, 20, 255));
        ImGui::TextUnformatted("Hz");
        ImGui::PopStyleColor();

        ImGui::PopID();
        drawVisButton(i);
    }
    for (int i = 0; i < kSSVEPBoardCount; ++i) resizeBoard(i);
    ImGui::SetCursorPos(backupCursorPos);
}

bool DrawSSVEPTestScreen(float dpi, ImFont* keyFont, const SSVEPBoardLayout& layout,
    const int* seq, int seqLen, int* seqIndex, int* seqCorrect, bool* seqHit, bool* seqDone,
    int refreshHz, std::uint64_t frame, unsigned int patternTex, unsigned int patternInvTex,
    bool holdStill) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f));
    ImGui::SetNextWindowSize(display);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
    ImGui::Begin("SSVEP Test", nullptr,
        ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoSavedSettings);

    const float iconGap = 6.0f * dpi;

    struct KeyArt {
        unsigned tex = 0;
        int w = 0;
        int h = 0;
    };
    static KeyArt artShort, artLong, artMouse[3];
    static bool texTried = false;
    if (!texTried) {
        texTried = true;
        artShort.tex = LoadComponentTexture(GetAssetPath("keys/shortkey.png").c_str(), &artShort.w, &artShort.h);
        artLong.tex = LoadComponentTexture(GetAssetPath("keys/longkey.png").c_str(), &artLong.w, &artLong.h);
        artMouse[0].tex = LoadComponentTexture(GetAssetPath("keys/mouse_1.png").c_str(), &artMouse[0].w, &artMouse[0].h);
        artMouse[1].tex = LoadComponentTexture(GetAssetPath("keys/mouse_2.png").c_str(), &artMouse[1].w, &artMouse[1].h);
        artMouse[2].tex = LoadComponentTexture(GetAssetPath("keys/mouse_3.png").c_str(), &artMouse[2].w, &artMouse[2].h);
    }

    const float lw = (artLong.w > 0) ? static_cast<float>(artLong.w) : 388.0f;
    const float lh = (artLong.h > 0) ? static_cast<float>(artLong.h) : 244.0f;

    auto boardSide = [&](int i) {
        return std::max(8.0f, display.x * ClampedBoardSizeFrac(layout.sizeFrac[i]));
    };
    auto boardFootprint = [&](int i, float side) {
        float dw = 0.0f, dh = 0.0f;
        KeyIconCatalog::DisplaySize(lw, lh, side, lw, lh, dw, dh);
        return side + iconGap + dh;
    };

    ImDrawList* draw = ImGui::GetWindowDrawList();

    auto& inputMgr = InputManager::GetInstance();
    double timeNow = glfwGetTime();

    for (int i = 0; i < 4; ++i) {
        if (!layout.visible[i]) continue;
        const float side = boardSide(i);
        const float xMax = std::max(0.0f, display.x - side);
        const float yMax = std::max(0.0f, display.y - boardFootprint(i, side));
        float x = std::clamp(layout.nx[i] * display.x, 0.0f, xMax);
        float y = std::clamp(layout.ny[i] * display.y, 0.0f, yMax);
        const ImVec2 a(x, y);
        const ImVec2 b(x + side, y + side);
        
        // 1. Time-Based Absolute Frequency Math
        bool contrast = SSVEPPatternHasContrast(layout.patternMode) && layout.contrastMode;
        double screenTarget = contrast ? (static_cast<double>(layout.customHz[i]) / 2.0) : static_cast<double>(layout.customHz[i]);
        double phase = holdStill ? 0.0 : std::fmod(timeNow * screenTarget, 1.0);
        bool on = holdStill || phase < 0.5;
        
        // 2. Alpha Interpolation
        float alpha = on ? 1.0f : 0.0f;
        if (!holdStill && layout.smoothMode) {
            alpha = 0.5f - 0.5f * static_cast<float>(std::cos(2.0 * 3.14159265358979 * phase));
        }

        ImU8 aVal = static_cast<ImU8>(alpha * 255.0f);

        // 3. Texture / Contrast Reversal Drawing
        if (SSVEPPatternHasContrast(layout.patternMode) && patternTex) {
            if (contrast && patternInvTex) {
                const ImU8 mixA = aVal;
                draw->AddImage((ImTextureID)(intptr_t)patternInvTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(255, 255, 255, 255));
                draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(255, 255, 255, mixA));
            } else {
                draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0,0), ImVec2(1,1), IM_COL32(aVal, aVal, aVal, 255));
            }
        } else {
            draw->AddRectFilled(a, b, IM_COL32(aVal, aVal, aVal, 255));
        }

        draw->AddRect(a, b, IM_COL32(80, 80, 80, 255));
        DrawSSVEPFixation(draw, a, side, alpha);
    }

    if (layout.visible[kSSVEPNullBoard]) {
        const float side = boardSide(kSSVEPNullBoard);
        const float xMax = std::max(0.0f, display.x - side);
        const float yMax = std::max(0.0f, display.y - side);
        const float x = std::clamp(layout.nx[kSSVEPNullBoard] * display.x, 0.0f, xMax);
        const float y = std::clamp(layout.ny[kSSVEPNullBoard] * display.y, 0.0f, yMax);
        const ImVec2 a(x, y);
        const ImVec2 b(x + side, y + side);
        draw->AddRectFilled(a, b, IM_COL32(212, 168, 55, 90));
        if (patternTex) {
            draw->AddImage((ImTextureID)(intptr_t)patternTex, a, b, ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
        }
        else {
            draw->AddRectFilled(a, b, IM_COL32(255, 255, 255, 255));
        }
        draw->AddRect(a, b, IM_COL32(184, 134, 11, 255), 0.0f, 0, 2.5f * dpi);
        DrawSSVEPFixation(draw, a, side, 1.0f);
    }

    for (int i = 0; i < 4; ++i) {
        if (!layout.visible[i]) continue;
        const float side = boardSide(i);
        const float xMax = std::max(0.0f, display.x - side);
        const float yMax = std::max(0.0f, display.y - boardFootprint(i, side));
        float x = std::clamp(layout.nx[i] * display.x, 0.0f, xMax);
        float y = std::clamp(layout.ny[i] * display.y, 0.0f, yMax);
        const ImGuiKey key = inputMgr.GetKey(i);
        const auto kind = KeyIconCatalog::KindFor(key);
        const KeyArt* art = nullptr;
        switch (kind) {
        case KeyIconCatalog::Kind::ShortKey:    art = &artShort; break;
        case KeyIconCatalog::Kind::LongKey:     art = &artLong; break;
        case KeyIconCatalog::Kind::MouseLeft:   art = &artMouse[0]; break;
        case KeyIconCatalog::Kind::MouseRight:  art = &artMouse[1]; break;
        case KeyIconCatalog::Kind::MouseMiddle: art = &artMouse[2]; break;
        default: break;
        }
        if (!art || !art->tex || art->w <= 0) continue;

        float dw = 0.0f, dh = 0.0f;
        KeyIconCatalog::DisplaySize(
            static_cast<float>(art->w), static_cast<float>(art->h), side, lw, lh, dw, dh);
        const float dx = x + 0.5f * (side - dw);
        const float dy = y + side + iconGap;
        draw->AddImage(ImTextureRef((ImTextureID)(intptr_t)art->tex), ImVec2(dx, dy), ImVec2(dx + dw, dy + dh));

        const std::string caption = KeyIconCatalog::Caption(key);
        if (!caption.empty()) {
            const bool longKey = (kind == KeyIconCatalog::Kind::LongKey);
            const float maxW = dw * (longKey ? 0.62f : 0.50f);
            const float maxH = dh * (longKey ? 0.22f : 0.34f);
            float fontSize = maxH;
            ImFont* font = keyFont ? keyFont : ImGui::GetFont();
            ImVec2 ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, caption.c_str());
            if (ts.x > maxW && ts.x > 1.0f) {
                fontSize *= maxW / ts.x;
                ts = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, caption.c_str());
            }
            const ImVec2 tp(
                dx + 0.5f * dw - 0.5f * ts.x,
                dy + dh * 0.38f - 0.5f * ts.y);
            draw->AddText(font, fontSize, tp, IM_COL32(26, 26, 26, 255), caption.c_str());
        }
    }

    const char* prompt = "Try to enter the sequence:";
    ImFont* promptFont = ImGui::GetFont();
    const float sidePad = 36.0f * dpi;
    const float maxRowW = std::max(64.0f, display.x - 2.0f * sidePad);
    float promptSize = std::min(22.0f * dpi, display.y * 0.035f);
    promptSize = std::max(14.0f * dpi, promptSize);
    ImVec2 promptTs = promptFont->CalcTextSizeA(promptSize, FLT_MAX, 0.0f, prompt);
    if (promptTs.x > maxRowW && promptTs.x > 1.0f) {
        promptSize *= maxRowW / promptTs.x;
        promptTs = promptFont->CalcTextSizeA(promptSize, FLT_MAX, 0.0f, prompt);
    }

    const float btnW = 180.0f * dpi;
    const float btnH = 52.0f * dpi;
    const float gapImg = 10.0f * dpi;
    const float firstGrow = 1.45f;
    const int nSeq = (seq && seqLen > 0) ? std::clamp(seqLen, 0, 12) : 0;
    const int cur = (seqIndex && nSeq > 0) ? std::clamp(*seqIndex, 0, nSeq) : 0;
    const bool finished = seqDone && *seqDone;

    auto artForBoard = [&](int board, const KeyArt*& art, ImGuiKey& key, KeyIconCatalog::Kind& kind) {
        key = inputMgr.GetKey(board);
        kind = KeyIconCatalog::KindFor(key);
        art = nullptr;
        switch (kind) {
        case KeyIconCatalog::Kind::ShortKey:    art = &artShort; break;
        case KeyIconCatalog::Kind::LongKey:     art = &artLong; break;
        case KeyIconCatalog::Kind::MouseLeft:   art = &artMouse[0]; break;
        case KeyIconCatalog::Kind::MouseRight:  art = &artMouse[1]; break;
        case KeyIconCatalog::Kind::MouseMiddle: art = &artMouse[2]; break;
        default: art = &artShort; kind = KeyIconCatalog::Kind::ShortKey; break;
        }
        if (!art || !art->tex || art->w <= 0) {
            art = &artShort;
            kind = KeyIconCatalog::Kind::ShortKey;
        }
    };

    float widths[12] = {};
    float heights[12] = {};
    float baseH = std::min(56.0f * dpi, display.y * 0.08f);
    const float boardWForH = (lh > 1.0f) ? (baseH * 2.0f * lw / lh) : (baseH * 2.0f);
    for (int i = 0; i < nSeq; ++i) {
        const KeyArt* art = nullptr;
        ImGuiKey key = ImGuiKey_None;
        KeyIconCatalog::Kind kind = KeyIconCatalog::Kind::None;
        artForBoard(seq[i], art, key, kind);
        float dw = 0.0f, dh = 0.0f;
        KeyIconCatalog::DisplaySize(
            static_cast<float>(std::max(art->w, 1)), static_cast<float>(std::max(art->h, 1)),
            boardWForH, lw, lh, dw, dh);
        const float grow = (!finished && i == cur) ? firstGrow : 1.0f;
        widths[i] = dw * grow;
        heights[i] = dh * grow;
    }
    float rowW = 0.0f;
    float rowH = 0.0f;
    for (int i = 0; i < nSeq; ++i) {
        rowW += widths[i];
        if (i + 1 < nSeq) rowW += gapImg;
        rowH = std::max(rowH, heights[i]);
    }
    const float promptGap = 10.0f * dpi;
    const float scoreGap = 8.0f * dpi;
    const float btnGap = 18.0f * dpi;
    float scoreSize = std::min(20.0f * dpi, display.y * 0.032f);
    scoreSize = std::max(14.0f * dpi, scoreSize);
    char scoreBuf[64] = "";
    if (finished && nSeq > 0 && seqCorrect) {
        const int ok = std::clamp(*seqCorrect, 0, nSeq);
        const int pct = static_cast<int>(std::lround(100.0 * static_cast<double>(ok) / static_cast<double>(nSeq)));
        std::snprintf(scoreBuf, sizeof(scoreBuf), "%d/%d  %d%%", ok, nSeq, pct);
    }
    ImVec2 scoreTs = promptFont->CalcTextSizeA(scoreSize, FLT_MAX, 0.0f, finished ? scoreBuf : "0/12  100%");
    float blockH = promptTs.y + promptGap + rowH + scoreGap + scoreTs.y + btnGap + btnH;
    float fit = 1.0f;
    if (rowW > maxRowW && rowW > 1.0f) fit = std::min(fit, maxRowW / rowW);
    const float maxBlockH = display.y * 0.42f;
    if (blockH > maxBlockH && blockH > 1.0f) fit = std::min(fit, maxBlockH / blockH);
    if (fit < 0.999f) {
        promptSize *= fit;
        promptTs = promptFont->CalcTextSizeA(promptSize, FLT_MAX, 0.0f, prompt);
        rowW = 0.0f;
        rowH = 0.0f;
        for (int i = 0; i < nSeq; ++i) {
            widths[i] *= fit;
            heights[i] *= fit;
            rowW += widths[i];
            if (i + 1 < nSeq) rowW += gapImg * fit;
            rowH = std::max(rowH, heights[i]);
        }
        blockH = promptTs.y + promptGap * fit + rowH + scoreGap * fit + scoreTs.y * fit + btnGap * fit + btnH;
        scoreSize *= fit;
        scoreTs = promptFont->CalcTextSizeA(scoreSize, FLT_MAX, 0.0f, finished ? scoreBuf : "0/12  100%");
    }

    const float g = (fit < 0.999f) ? fit : 1.0f;
    const float blockTop = 0.5f * (display.y - blockH);
    const float promptX = 0.5f * (display.x - promptTs.x);
    const float promptY = blockTop;
    draw->AddText(promptFont, promptSize, ImVec2(promptX, promptY), IM_COL32(240, 240, 240, 255), prompt);

    float imgX = 0.5f * (display.x - rowW);
    const float imgMidY = promptY + promptTs.y + promptGap * g + 0.5f * rowH;
    for (int i = 0; i < nSeq; ++i) {
        const KeyArt* art = nullptr;
        ImGuiKey key = ImGuiKey_None;
        KeyIconCatalog::Kind kind = KeyIconCatalog::Kind::None;
        artForBoard(seq[i], art, key, kind);
        const float dw = widths[i];
        const float dh = heights[i];
        const float x0 = imgX;
        const float y0 = imgMidY - 0.5f * dh;

        ImU32 tint = IM_COL32(255, 255, 255, 72);
        if (i < cur) {
            const bool ok = seqHit && seqHit[i];
            tint = ok ? IM_COL32(140, 230, 150, 230) : IM_COL32(230, 110, 110, 230);
        }
        else if (!finished && i == cur) {
            tint = IM_COL32(255, 255, 255, 255);
        }

        draw->AddImage(
            ImTextureRef((ImTextureID)(intptr_t)art->tex),
            ImVec2(x0, y0), ImVec2(x0 + dw, y0 + dh),
            ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f),
            tint);

        const unsigned char capA = (unsigned char)((tint >> IM_COL32_A_SHIFT) & 0xFF);
        const std::string caption = KeyIconCatalog::Caption(key);
        if (!caption.empty() && art->tex) {
            const bool longKey = (kind == KeyIconCatalog::Kind::LongKey);
            const float maxW = dw * (longKey ? 0.62f : 0.50f);
            const float maxH = dh * (longKey ? 0.22f : 0.34f);
            float capSize = maxH;
            ImFont* font = keyFont ? keyFont : ImGui::GetFont();
            ImVec2 ts = font->CalcTextSizeA(capSize, FLT_MAX, 0.0f, caption.c_str());
            if (ts.x > maxW && ts.x > 1.0f) {
                capSize *= maxW / ts.x;
                ts = font->CalcTextSizeA(capSize, FLT_MAX, 0.0f, caption.c_str());
            }
            const ImVec2 tp(x0 + 0.5f * dw - 0.5f * ts.x, y0 + dh * 0.38f - 0.5f * ts.y);
            draw->AddText(font, capSize, tp, IM_COL32(26, 26, 26, capA), caption.c_str());
        }
        imgX += dw + gapImg * g;
    }

    if (finished && scoreBuf[0] != '\0') {
        const float scoreY = imgMidY + 0.5f * rowH + scoreGap * g;
        const float scoreX = 0.5f * (display.x - scoreTs.x);
        draw->AddText(promptFont, scoreSize, ImVec2(scoreX, scoreY), IM_COL32(255, 220, 80, 255), scoreBuf);
    }

    ImGui::SetCursorScreenPos(ImVec2(
        0.5f * (display.x - btnW),
        blockTop + blockH - btnH));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.12f, 0.12f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.22f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.70f, 0.08f, 0.08f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    const bool exitClicked = ImGui::Button("Exit", ImVec2(btnW, btnH));
    const bool exitHovered = ImGui::IsItemHovered();
    ImGui::PopStyleColor(4);

    if (!finished && !exitClicked && seqIndex && seqCorrect && seqHit && seqDone && nSeq > 0 && cur < nSeq) {
        int pressedBoard = -1;
        for (int b = 0; b < 4; ++b) {
            const ImGuiKey k = inputMgr.GetKey(b);
            if (k == ImGuiKey_None) continue;
            const bool mouseKey = (k == ImGuiKey_MouseLeft || k == ImGuiKey_MouseRight || k == ImGuiKey_MouseMiddle);
            if (mouseKey && exitHovered) continue;
            if (ImGui::IsKeyPressed(k, false)) {
                pressedBoard = b;
                break;
            }
        }
        if (pressedBoard >= 0) {
            const bool ok = (pressedBoard == seq[cur]);
            seqHit[cur] = ok;
            if (ok) ++(*seqCorrect);
            ++(*seqIndex);
            if (*seqIndex >= nSeq) *seqDone = true;
        }
    }

    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(3);
    return exitClicked;
}

#if defined(_WIN32) || defined(_WIN64)
void SelectFolderDialog(char* targetBuffer, size_t bufferSize, std::atomic<bool>& isWaitingFlag) {
    if (isWaitingFlag.load()) return;
    isWaitingFlag.store(true);

    std::thread dialogThread([targetBuffer, bufferSize, &isWaitingFlag]() {
        HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        if (SUCCEEDED(hr)) {
            IFileOpenDialog* pFileOpen = nullptr;
            hr = CoCreateInstance(CLSID_FileOpenDialog, NULL, CLSCTX_ALL,
                IID_IFileOpenDialog, reinterpret_cast<void**>(&pFileOpen));
            if (SUCCEEDED(hr)) {
                DWORD dwOptions = 0;
                pFileOpen->GetOptions(&dwOptions);
                pFileOpen->SetOptions(dwOptions | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
                if (SUCCEEDED(pFileOpen->Show(NULL))) {
                    IShellItem* pItem = nullptr;
                    if (SUCCEEDED(pFileOpen->GetResult(&pItem))) {
                        PWSTR pszFilePath = nullptr;
                        if (SUCCEEDED(pItem->GetDisplayName(SIGDN_FILESYSPATH, &pszFilePath))) {
                            WideCharToMultiByte(CP_UTF8, 0, pszFilePath, -1,
                                targetBuffer, static_cast<int>(bufferSize), NULL, NULL);
                            CoTaskMemFree(pszFilePath);
                        }
                        pItem->Release();
                    }
                }
                pFileOpen->Release();
            }
            CoUninitialize();
        }
        isWaitingFlag.store(false);
    });
    dialogThread.detach();
}
#endif
} // namespace

std::string BuildCsvPath(std::string dir, std::string file) {
    if (file.empty()) file = "eeg_recording.csv";

    for (char& c : file) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            c = '_';
        }
    }
    const auto dot = file.find_last_of('.');
    if (dot == std::string::npos || file.substr(dot) != ".csv") {
        file += ".csv";
    }

    if (dir.empty()) return file;
    return (std::filesystem::path(dir) / file).string();
}

std::string UIManager::GetFullRecordPath() const {
    return BuildCsvPath(recordDirectory, recordFileName);
}

bool WriteCalibrationCsv(const std::string& path, bool withBoard,
    const std::vector<std::pair<std::string, SSVEPCalibrationTrial>>& trials, std::string& error)
{
    std::ofstream file(path, std::ios::out | std::ios::trunc | std::ios::binary);
    if (!file.is_open()) {
        error = "Could not open " + path;
        return false;
    }
    file << std::setprecision(6);
    if (withBoard) file << "Board,";
    file << "Channel_1,Channel_2,Channel_3,Channel_4\n";
    for (const auto& item : trials) {
        for (const auto& sample : item.second.samples) {
            if (withBoard) file << item.first << ',';
            file << sample[0] << ',' << sample[1] << ',' << sample[2] << ',' << sample[3] << '\n';
        }
    }
    if (!file.good()) {
        error = "Could not write " + path;
        return false;
    }
    return true;
}

void UIManager::FillDefaultRecordName() {
    std::time_t raw = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &raw);
#else
    localtime_r(&raw, &local);
#endif
    std::ostringstream ss;
    ss << std::setfill('0')
        << "eeg_"
        << std::setw(2) << (local.tm_mon + 1) << "_"
        << std::setw(2) << local.tm_mday << "_"
        << std::setw(2) << local.tm_hour << "_"
        << std::setw(2) << local.tm_min << "_"
        << std::setw(2) << local.tm_sec;
    const std::string name = ss.str();
    std::snprintf(recordFileName, sizeof(recordFileName), "%s", name.c_str());
}

void UIManager::OpenCalibrationSave(int board) {
    calibSaveAll = false;
    calibSaveSelection = false;
    calibSaveBoard = board;
    FillCalibrationSaveName();
    showCalibSavePanel = true;
    m_recenterCalibSavePanel = true;
}

void UIManager::OpenCalibrationSaveMask(const bool mask[kSSVEPBoardCount]) {
    int count = 0;
    int only = -1;
    for (int i = 0; i < kSSVEPBoardCount; ++i) {
        calibSaveMask[i] = mask && mask[i];
        if (calibSaveMask[i]) {
            ++count;
            only = i;
        }
    }
    if (count <= 0) return;
    if (count == 1) {
        OpenCalibrationSave(only);
        return;
    }
    calibSaveAll = false;
    calibSaveSelection = true;
    calibSaveBoard = -1;
    FillCalibrationSaveName();
    showCalibSavePanel = true;
    m_recenterCalibSavePanel = true;
}

void UIManager::FillCalibrationSaveName() {
    std::time_t raw = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &raw);
#else
    localtime_r(&raw, &local);
#endif
    char tag[64];
    if (calibSaveAll || calibSaveSelection) {
        std::snprintf(tag, sizeof(tag), calibSaveSelection ? "calib_selected" : "calib_all");
    }
    else if (SSVEPBoardIsNull(calibSaveBoard)) {
        std::snprintf(tag, sizeof(tag), "calib_Null");
    }
    else if (calibSaveBoard >= 0 && calibSaveBoard < kSSVEPFlickerBoardCount) {
        std::snprintf(tag, sizeof(tag), "calib_%.1fHz", SSVEPBoardLayout.customHz[calibSaveBoard]);
    }
    else {
        std::snprintf(tag, sizeof(tag), "calib");
    }
    char name[160];
    std::snprintf(name, sizeof(name), "%s_%02d_%02d_%02d_%02d_%02d",
        tag, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min, local.tm_sec);
    std::snprintf(calibSaveFileName, sizeof(calibSaveFileName), "%s", name);
}

void UIManager::DropCalibrationIfFrequencyChanged() {
    if (!m_calibHzInit) {
        for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) {
            m_calibHzSeen[i] = SSVEPBoardLayout.customHz[i];
        }
        m_calibHzInit = true;
        return;
    }
    for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) {
        if (std::fabs(m_calibHzSeen[i] - SSVEPBoardLayout.customHz[i]) > 0.05f) {
            SSVEPCalibration.ClearTrial(i);
            m_calibHzSeen[i] = SSVEPBoardLayout.customHz[i];
        }
    }
}

void UIManager::DrawRecordConfigPopup() {
    if (!showRecordPanel) return;

    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 workPos = vp->WorkPos;
    const ImVec2 workSize = vp->WorkSize;
    const bool displayOk = workSize.x > 64.0f && workSize.y > 64.0f;
    const ImVec2 center = vp->GetCenter();

    const bool bringToFront = m_recenterRecordPanel;
    if (displayOk) {
        if (m_recenterRecordPanel) {
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);
            m_recenterRecordPanel = false;
        }
        else {
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowCollapsed(false, ImGuiCond_Appearing);
        }
    }

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("Record Configuration", &showRecordPanel, flags);
    ImGui::SetWindowCollapsed(false);

    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const bool offscreen = pos.x + size.x < workPos.x + 48.0f ||
        pos.y + 24.0f < workPos.y ||
        pos.x > workPos.x + workSize.x - 48.0f ||
        pos.y > workPos.y + workSize.y - 48.0f;
    if (displayOk && offscreen) {
        ImGui::SetWindowPos(ImVec2(center.x - size.x * 0.5f, center.y - size.y * 0.5f));
    }
    if (bringToFront || ImGui::IsWindowAppearing()) {
        ImGui::SetWindowFocus();
    }

    ImGui::Text("Enter filename:");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(280.0f * m_dpiScale);
    ImGui::InputText("##filename", recordFileName, sizeof(recordFileName));
    ImGui::SameLine();
    ImGui::TextUnformatted(".csv");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::Text("Save in:");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 100.0f * m_dpiScale);
    ImGui::InputText("##directory", recordDirectory, sizeof(recordDirectory));
    ImGui::SameLine();
#if defined(_WIN32) || defined(_WIN64)
    if (isFolderDialogWaiting.load()) {
        ImGui::BeginDisabled();
        ImGui::Button("Waiting...", ImVec2(90.0f * m_dpiScale, 0));
        ImGui::EndDisabled();
    }
    else if (ImGui::Button("Browse...", ImVec2(90.0f * m_dpiScale, 0))) {
        SelectFolderDialog(recordDirectory, sizeof(recordDirectory), isFolderDialogWaiting);
    }
#else
    ImGui::TextDisabled("type path");
#endif

    ImGui::Spacing();
    ImGui::BeginDisabled(!isConnected || isRecording.load());
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.70f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.80f, 0.30f, 1.0f));
    if (ImGui::Button("Start Recording", ImVec2(-1, 40.0f * m_dpiScale))) {
        reqStartRecord = true;
        showRecordPanel = false;
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();
    if (!isConnected && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("Connect the board first");
    }

    ImGui::End();
}

void UIManager::DrawCalibrationSavePopup() {
    if (!showCalibSavePanel) return;

    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 workPos = vp->WorkPos;
    const ImVec2 workSize = vp->WorkSize;
    const bool displayOk = workSize.x > 64.0f && workSize.y > 64.0f;
    const ImVec2 center = vp->GetCenter();

    const bool bringToFront = m_recenterCalibSavePanel;
    if (displayOk) {
        if (m_recenterCalibSavePanel) {
            ImGui::SetNextWindowPos(center, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowCollapsed(false, ImGuiCond_Always);
            m_recenterCalibSavePanel = false;
        }
        else {
            ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
            ImGui::SetNextWindowCollapsed(false, ImGuiCond_Appearing);
        }
    }

    const ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings;
    ImGui::Begin("Save in", &showCalibSavePanel, flags);
    ImGui::SetWindowCollapsed(false);

    const ImVec2 pos = ImGui::GetWindowPos();
    const ImVec2 size = ImGui::GetWindowSize();
    const bool offscreen = pos.x + size.x < workPos.x + 48.0f ||
        pos.y + 24.0f < workPos.y ||
        pos.x > workPos.x + workSize.x - 48.0f ||
        pos.y > workPos.y + workSize.y - 48.0f;
    if (displayOk && offscreen) {
        ImGui::SetWindowPos(ImVec2(center.x - size.x * 0.5f, center.y - size.y * 0.5f));
    }
    if (bringToFront || ImGui::IsWindowAppearing()) {
        ImGui::SetWindowFocus();
    }

    ImGui::Text("Enter filename:");
    ImGui::Spacing();
    ImGui::SetNextItemWidth(280.0f * m_dpiScale);
    ImGui::InputText("##calibFilename", calibSaveFileName, sizeof(calibSaveFileName));
    ImGui::SameLine();
    ImGui::TextUnformatted(".csv");
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::Text("Save in:");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - 100.0f * m_dpiScale);
    ImGui::InputText("##calibDirectory", recordDirectory, sizeof(recordDirectory));
    ImGui::SameLine();
#if defined(_WIN32) || defined(_WIN64)
    if (isFolderDialogWaiting.load()) {
        ImGui::BeginDisabled();
        ImGui::Button("Waiting...", ImVec2(90.0f * m_dpiScale, 0));
        ImGui::EndDisabled();
    }
    else if (ImGui::Button("Browse...", ImVec2(90.0f * m_dpiScale, 0))) {
        SelectFolderDialog(recordDirectory, sizeof(recordDirectory), isFolderDialogWaiting);
    }
#else
    ImGui::TextDisabled("type path");
#endif

    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20f, 0.70f, 0.22f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28f, 0.80f, 0.30f, 1.0f));
    if (ImGui::Button("Save", ImVec2(-1, 40.0f * m_dpiScale))) {
        std::vector<std::pair<std::string, SSVEPCalibrationTrial>> trials;
        auto pushBoard = [&](int board) {
            SSVEPCalibrationTrial trial;
            SSVEPCalibration.CopyTrial(board, trial);
            if (!trial.complete || trial.samples.empty()) return false;
            char label[32];
            if (SSVEPBoardIsNull(board)) std::snprintf(label, sizeof(label), "Null");
            else std::snprintf(label, sizeof(label), "%.1fHz", SSVEPBoardLayout.customHz[board]);
            trials.emplace_back(label, std::move(trial));
            return true;
        };

        bool ready = true;
        const bool multi = calibSaveAll || calibSaveSelection;
        if (multi) {
            int flicker[kSSVEPFlickerBoardCount];
            for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) flicker[i] = i;
            std::sort(flicker, flicker + kSSVEPFlickerBoardCount, [&](int a, int b) {
                if (SSVEPBoardLayout.customHz[a] != SSVEPBoardLayout.customHz[b]) {
                    return SSVEPBoardLayout.customHz[a] < SSVEPBoardLayout.customHz[b];
                }
                return a < b;
            });
            auto take = [&](int board) {
                if (calibSaveSelection && !calibSaveMask[board]) return;
                if (!pushBoard(board)) ready = false;
            };
            take(kSSVEPNullBoard);
            for (int i = 0; i < kSSVEPFlickerBoardCount; ++i) take(flicker[i]);
            if (trials.empty()) ready = false;
        }
        else {
            ready = pushBoard(calibSaveBoard);
        }

        if (!ready) {
            calibSaveError = "That calibration is no longer available.";
            showCalibSaveError = true;
        }
        else {
            std::string error;
            const std::string path = BuildCsvPath(recordDirectory, calibSaveFileName);
            if (!WriteCalibrationCsv(path, multi, trials, error)) {
                calibSaveError = error;
                showCalibSaveError = true;
            }
            else {
                showCalibSavePanel = false;
            }
        }
    }
    ImGui::PopStyleColor(2);

    ImGui::End();
}

void UIManager::DrawNavMenu() {
    const float menuW = 300.0f * m_dpiScale;
    int winH = 0;
    if (window) glfwGetWindowSize(window, nullptr, &winH);
    const float windowBottom = winH > 0 ? static_cast<float>(winH) : ImGui::GetIO().DisplaySize.y;
    const float maxH = std::max(180.0f * m_dpiScale, windowBottom - navMenuY - 10.0f * m_dpiScale);
    ImGui::SetNextWindowPos(ImVec2(navMenuX, navMenuY), ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(menuW, 0.0f), ImVec2(menuW, maxH));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * m_dpiScale, 10.0f * m_dpiScale));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.0f * m_dpiScale, 4.0f * m_dpiScale));
    if (!ImGui::BeginPopup("##AppNavMenu")) {
        ImGui::PopStyleVar(2);
        return;
    }

    const ImVec4 ink(0.11f, 0.23f, 0.29f, 1.0f);
    const ImVec4 white(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 impedanceBg(1.00f, 0.62f, 0.08f, 1.0f);
    const ImVec4 connectionBg(0.10f, 0.68f, 0.32f, 1.0f);
    const ImVec4 flickerBg(0.02f, 0.58f, 0.78f, 1.0f);
    const ImVec4 gameBg(0.58f, 0.24f, 0.78f, 1.0f);
    const float rowH = 24.0f * m_dpiScale;

    auto closeMenu = []() { ImGui::CloseCurrentPopup(); };
    auto row = [&](const char* label, bool current, const ImVec4& bg, const ImVec4& fg, bool strong) {
        const ImVec4 hover(
            std::min(1.0f, bg.x + 0.08f),
            std::min(1.0f, bg.y + 0.08f),
            std::min(1.0f, bg.z + 0.08f),
            1.0f);
        const ImVec4 shown = current && !strong
            ? ImVec4(0.78f, 0.88f, 0.92f, 1.0f)
            : bg;
        ImGui::PushStyleColor(ImGuiCol_Header, shown);
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, hover);
        ImGui::PushStyleColor(ImGuiCol_HeaderActive, hover);
        ImGui::PushStyleColor(ImGuiCol_Text, fg);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * m_dpiScale);
        const bool clicked = ImGui::Selectable(label, true, 0, ImVec2(0.0f, rowH));
        if (current) {
            const ImVec2 a = ImGui::GetItemRectMin();
            const ImVec2 b = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(a, b, IM_COL32(27, 58, 75, 255), 6.0f * m_dpiScale, 0, 2.0f * m_dpiScale);
        }
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(4);
        return clicked;
    };
    auto plain = ImVec4(0.93f, 0.95f, 0.96f, 1.0f);
    auto section = [&](const char* label, bool current, const ImVec4& bg) {
        ImFont* headerFont = nullptr;
        if (fonts.find(20) != fonts.end()) headerFont = fonts[20];
        if (headerFont) ImGui::PushFont(headerFont);
        const bool clicked = row(label, current, bg, white, true);
        if (headerFont) ImGui::PopFont();
        return clicked;
    };
    auto caption = [&](const char* text) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.38f, 0.45f, 0.50f, 1.0f));
        ImGui::TextUnformatted(text);
        ImGui::PopStyleColor();
    };
    auto beginGroup = [&](const char* id) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 8.0f * m_dpiScale);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * m_dpiScale, 6.0f * m_dpiScale));
        ImGui::BeginChild(id, ImVec2(0.0f, 0.0f),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
    };
    auto endGroup = [&]() {
        ImGui::EndChild();
        ImGui::PopStyleVar(2);
        ImGui::PopStyleColor();
    };

    if (section("Board", sideTab == 0, ImVec4(0.11f, 0.23f, 0.29f, 1.0f))) {
        sideTab = 0;
        closeMenu();
    }
    beginGroup("##navBoard");
    if (row("Checklist", sideTab == 0 && boardTab == 0, plain, ink, false)) {
        sideTab = 0;
        boardTab = 0;
        selectBoardTab = true;
        closeMenu();
    }
    caption("Checklist steps");
    beginGroup("##navSteps");
    const char* steps[5] = { "Dongle", "Switch", "Address", "Impedance", "Connection" };
    for (int i = 0; i < 5; ++i) {
        char label[40];
        snprintf(label, sizeof(label), "%d. %s##navStep%d", i + 1, steps[i], i);
        const bool connection = i == 4;
        const ImVec4 bg = connection ? connectionBg : plain;
        const ImVec4 fg = connection ? white : ink;
        if (row(label, sideTab == 0 && boardTab == 0 && checklistStep == i, bg, fg, connection)) {
            sideTab = 0;
            boardTab = 0;
            selectBoardTab = true;
            checklistStep = i;
            closeMenu();
        }
    }
    endGroup();
    if (row("Impedance Check", sideTab == 0 && boardTab == 1, impedanceBg, white, true)) {
        sideTab = 0;
        boardTab = 1;
        selectBoardTab = true;
        closeMenu();
    }
    endGroup();

    ImGui::Spacing();
    if (section("SSVEP", sideTab == 1, ImVec4(0.08f, 0.36f, 0.48f, 1.0f))) {
        sideTab = 1;
        closeMenu();
    }
    beginGroup("##navSsvep");
    if (row("Flickering Boards", sideTab == 1 && lessonStep == 0, flickerBg, white, true)) {
        sideTab = 1;
        lessonStep = 0;
        closeMenu();
    }
    beginGroup("##navFlicker");
    if (row("1. Calibrate", sideTab == 1 && lessonStep == 0 && lightsView == 1, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 0;
        lightsView = 1;
        closeMenu();
    }
    if (row("2. Boards", sideTab == 1 && lessonStep == 0 && lightsView == 0, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 0;
        lightsView = 0;
        closeMenu();
    }
    endGroup();
    if (row("EEG Signals", sideTab == 1 && lessonStep == 1, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 1;
        closeMenu();
    }
    beginGroup("##navEeg");
    if (row("1. Lines", sideTab == 1 && lessonStep == 1 && wavesView == 0, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 1;
        wavesView = 0;
        closeMenu();
    }
    if (row("2. Bands", sideTab == 1 && lessonStep == 1 && wavesView == 1, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 1;
        wavesView = 1;
        closeMenu();
    }
    endGroup();
    if (row("SSVEP Detection", sideTab == 1 && lessonStep == 2, plain, ink, false)) {
        sideTab = 1;
        lessonStep = 2;
        closeMenu();
    }
    endGroup();

    ImGui::Spacing();
    if (section("Game", sideTab == 2, ImVec4(0.11f, 0.23f, 0.29f, 1.0f))) {
        sideTab = 2;
        closeMenu();
    }
    beginGroup("##navGame");
    if (row("1. TypeRacer", sideTab == 2 && gameTab == 0, gameBg, white, true)) {
        sideTab = 2;
        gameTab = 0;
        selectGameTab = true;
        closeMenu();
    }
    if (row("2. Racecar", sideTab == 2 && gameTab == 1, plain, ink, false)) {
        sideTab = 2;
        gameTab = 1;
        selectGameTab = true;
        closeMenu();
    }
    endGroup();

    ImGui::EndPopup();
    ImGui::PopStyleVar(2);
}

void UIManager::DrawSignalEEGPanel() {
    const ImVec2 avail = ImGui::GetContentRegionAvail();
    const float recBtnW = 120.0f * m_dpiScale;
    const float recBtnH = 32.0f * m_dpiScale;
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (avail.x - recBtnW) * 0.5f));
    if (!isRecording.load()) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.70f, 0.70f, 0.70f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.80f, 0.80f, 1.0f));
        if (ImGui::Button("Record", ImVec2(recBtnW, recBtnH))) {
            FillDefaultRecordName();
            showRecordPanel = true;
            m_recenterRecordPanel = true;
        }
        ImGui::PopStyleColor(2);
    }
    else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.90f, 0.20f, 0.20f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(1.00f, 0.30f, 0.30f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        if (ImGui::Button("Stop", ImVec2(recBtnW, recBtnH))) {
            reqStopRecord = true;
        }
        ImGui::PopStyleColor(3);
    }

    EEGPlotSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(eegPlotMutex);
        snap = eegPlot;
    }

    const float gapX = ImGui::GetStyle().ItemSpacing.x;
    const float gapY = ImGui::GetStyle().ItemSpacing.y;
    const ImVec2 gridOrigin = ImGui::GetCursorScreenPos();
    const ImVec2 grid = ImGui::GetContentRegionAvail();
    const float rowH = std::max(72.0f * m_dpiScale, std::floor((grid.y - gapY * 3.0f) / 4.0f));
    const float imageW = rowH;
    const float plotW = std::max(80.0f, grid.x - imageW - gapX);
    const float windowH = 5.0f;

    double xMax = windowH;
    for (int ch = 0; ch < 4; ++ch) {
        const int n = std::clamp(snap.count[ch], 0, kEEGPlotCapacity);
        if (snap.hadData[ch] && n > 1) xMax = std::max(xMax, static_cast<double>(snap.t[ch][n - 1]));
    }
    const double xMin = xMax - windowH;

    const ImVec4 liveCols[4] = {
        ImVec4(0.20f, 0.62f, 0.92f, 1.0f),
        ImVec4(0.95f, 0.55f, 0.16f, 1.0f),
        ImVec4(0.28f, 0.74f, 0.42f, 1.0f),
        ImVec4(0.78f, 0.38f, 0.74f, 1.0f)
    };
    const ImGuiChildFlags boxFlags = ImGuiChildFlags_Borders;
    const ImGuiWindowFlags noScroll = ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

    for (int ch = 0; ch < 4; ++ch) {
        const float y = gridOrigin.y + ch * (rowH + gapY);
        ImGui::PushID(ch);
        ImGui::SetCursorScreenPos(ImVec2(gridOrigin.x, y));
        ImGui::BeginChild("##wavePlaceholder", ImVec2(imageW, rowH), boxFlags, noScroll);
        if (waveChannelTex[ch] != 0 && waveChannelW[ch] > 0 && waveChannelH[ch] > 0) {
            const ImVec2 winPos = ImGui::GetWindowPos();
            const ImVec2 winSize = ImGui::GetWindowSize();
            const float inset = 3.0f * m_dpiScale;
            const ImVec2 a(winPos.x + inset, winPos.y + inset);
            const ImVec2 b(winPos.x + winSize.x - inset, winPos.y + winSize.y - inset);
            const float availW = std::max(1.0f, b.x - a.x);
            const float availH = std::max(1.0f, b.y - a.y);
            const float aspect = static_cast<float>(waveChannelW[ch]) / static_cast<float>(waveChannelH[ch]);
            float drawW = availW;
            float drawH = drawW / aspect;
            if (drawH > availH) {
                drawH = availH;
                drawW = drawH * aspect;
            }
            const ImVec2 origin(a.x + (availW - drawW) * 0.5f, a.y + (availH - drawH) * 0.5f);
            ImGui::GetWindowDrawList()->AddImage(
                (ImTextureID)(intptr_t)waveChannelTex[ch],
                origin, ImVec2(origin.x + drawW, origin.y + drawH));
        }
        else {
            const char* hold = "Electrode";
            char channelName[24];
            snprintf(channelName, sizeof(channelName), "Channel %d", ch + 1);
            const ImVec2 holdSize = ImGui::CalcTextSize(hold);
            const ImVec2 nameSize = ImGui::CalcTextSize(channelName);
            const float blockH = holdSize.y + ImGui::GetStyle().ItemSpacing.y + nameSize.y;
            const ImVec2 box = ImGui::GetContentRegionAvail();
            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + std::max(0.0f, (box.y - blockH) * 0.5f));
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (box.x - holdSize.x) * 0.5f));
            ImGui::TextDisabled("%s", hold);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (box.x - nameSize.x) * 0.5f));
            ImGui::TextUnformatted(channelName);
        }
        ImGui::EndChild();

        ImGui::SetCursorScreenPos(ImVec2(gridOrigin.x + imageW + gapX, y));
        ImGui::BeginChild("##waveTrace", ImVec2(plotW, rowH), boxFlags, noScroll);
        const int n = std::clamp(snap.count[ch], 0, kEEGPlotCapacity);
        const bool hadData = snap.hadData[ch] && n > 1;
        char chLabel[16];
        snprintf(chLabel, sizeof(chLabel), "Ch %d", ch + 1);
        ImGui::TextUnformatted(chLabel);

        float yDisp[kEEGPlotCapacity];
        double yMin = -100.0;
        double yMax = 100.0;
        if (hadData) {
            double mean = 0.0;
            for (int i = 0; i < n; ++i) mean += snap.y[ch][i];
            mean /= static_cast<double>(n);
            float lo = 0.0f;
            float hi = 0.0f;
            for (int i = 0; i < n; ++i) {
                yDisp[i] = snap.y[ch][i] - static_cast<float>(mean);
                if (i == 0 || yDisp[i] < lo) lo = yDisp[i];
                if (i == 0 || yDisp[i] > hi) hi = yDisp[i];
            }
            const float span = std::max(50.0f, hi - lo);
            const float pad = span * 0.12f;
            yMin = lo - pad;
            yMax = hi + pad;
        }

        ImPlot::PushStyleVar(ImPlotStyleVar_PlotPadding, ImVec2(4.0f * m_dpiScale, 4.0f * m_dpiScale));
        ImPlot::PushStyleVar(ImPlotStyleVar_LabelPadding, ImVec2(2.0f * m_dpiScale, 2.0f * m_dpiScale));

        char plotId[32];
        snprintf(plotId, sizeof(plotId), "##eeg_plot_%d", ch);
        const ImVec2 plotSize(ImGui::GetContentRegionAvail().x, ImGui::GetContentRegionAvail().y);
        const ImPlotFlags flags = ImPlotFlags_NoTitle | ImPlotFlags_NoLegend |
            ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;
        if (ImPlot::BeginPlot(plotId, plotSize, flags)) {
            ImPlot::SetupAxes(ch == 3 ? "Time (s)" : nullptr, "\xC2\xB5V", ImPlotAxisFlags_Lock, ImPlotAxisFlags_Lock);
            ImPlot::SetupAxesLimits(xMin, xMax, yMin, yMax, ImPlotCond_Always);
            if (hadData) {
                ImPlotSpec spec;
                spec.LineColor = liveCols[ch];
                spec.LineWeight = 1.4f;
                spec.Flags = ImPlotItemFlags_NoLegend;
                ImPlot::PlotLine("eeg", snap.t[ch].data(), yDisp, n, spec);
            }
            ImPlot::EndPlot();
        }
        ImPlot::PopStyleVar(2);
        ImGui::EndChild();
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(ImVec2(gridOrigin.x, gridOrigin.y + 4.0f * rowH + 3.0f * gapY));
    ImGui::Dummy(ImVec2(grid.x, 0.0f));
}

namespace {
const char* FormatHz(float hz, char* buf, int n) {
    if (std::fabs(hz - std::round(hz)) < 0.06f) snprintf(buf, n, "%.0f", std::round(hz));
    else snprintf(buf, n, "%.2f", hz);
    return buf;
}
}

void DrawSSVEPScoreGraph(const SSVEPDetectSnapshot& snap) {
    char hzBuf[4][16];
    for (int i = 0; i < 4; ++i) FormatHz(snap.targetHz[i], hzBuf[i], sizeof(hzBuf[i]));

    if (!snap.ready) {
        ImGui::Text("Collecting EEG for SSVEP… %.1f / %.0f s",
            snap.secondsCollected, snap.windowSec);
    }
    else if (snap.votedWinner >= 0) {
        ImGui::Text("Detected: %s Hz    FBCCA %.3f    SNR %.2f",
            hzBuf[snap.votedWinner], snap.corr[snap.votedWinner], snap.harmonicSnr[snap.votedWinner]);
    }
    else if (snap.windowWinner >= 0 && snap.snrGate[snap.windowWinner]) {
        ImGui::Text("Below threshold: %s Hz    SNR %.2f <= %.2f",
            hzBuf[snap.windowWinner], snap.harmonicSnr[snap.windowWinner], snap.appliedSnr[snap.windowWinner]);
    }
    else {
        ImGui::Text("Collecting EEG for SSVEP… %.1f / %.0f s",
            snap.secondsCollected, snap.windowSec);
    }

    const float plotH = std::max(48.0f, ImGui::GetContentRegionAvail().y);
    const ImPlotFlags flags = ImPlotFlags_NoTitle | ImPlotFlags_NoLegend |
        ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;

    float minHz = snap.targetHz[0];
    float maxHz = snap.targetHz[0];
    for (int i = 1; i < 4; ++i) {
        if (snap.targetHz[i] < minHz) minHz = snap.targetHz[i];
        if (snap.targetHz[i] > maxHz) maxHz = snap.targetHz[i];
    }
    double plotMin = static_cast<double>(minHz) - 2.0;
    double plotMax = static_cast<double>(maxHz) + 2.0;

    const int curvePoints = 100;
    double xs[curvePoints];
    double ys[curvePoints];
    const double sigma = 1.2;
    const double two_sigma_sq = 2.0 * sigma * sigma;
    double distMaxY = 0.01;

    for (int p = 0; p < curvePoints; ++p) {
        xs[p] = plotMin + p * (plotMax - plotMin) / (curvePoints - 1);
        double y_val = 0.0;
        for (int i = 0; i < 4; ++i) {
            double diff = xs[p] - snap.targetHz[i];
            double weight = std::max(0.0f, snap.corr[i]);
            y_val += weight * std::exp(-(diff * diff) / two_sigma_sq);
        }
        ys[p] = y_val;
        if (y_val > distMaxY) distMaxY = y_val;
    }

    const bool detected = snap.ready && snap.votedWinner >= 0;
    const ImVec4 areaColor = detected
        ? ImVec4(0.85f, 0.20f, 0.15f, 1.0f)
        : ImVec4(0.18f, 0.18f, 0.20f, 1.0f);

    if (ImPlot::BeginPlot("##SSVEP_cca_dist", ImVec2(-1.0f, plotH), flags)) {
        ImPlot::SetupAxes("Target Frequencies (Hz)", "FBCCA score", ImPlotAxisFlags_NoGridLines, ImPlotAxisFlags_None);
        ImPlot::SetupAxesLimits(plotMin, plotMax, 0.0, distMaxY * 1.15, ImPlotCond_Always);

        ImPlotSpec fillSpec;
        fillSpec.FillColor = areaColor;
        fillSpec.FillAlpha = detected ? 0.40f : 0.90f;
        fillSpec.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotShaded("##cca_fill", xs, ys, curvePoints, 0.0, fillSpec);

        ImPlotSpec lineSpec;
        lineSpec.LineColor = areaColor;
        lineSpec.LineWeight = 2.0f;
        lineSpec.Flags = ImPlotItemFlags_NoLegend;
        ImPlot::PlotLine("cca_curve", xs, ys, curvePoints, lineSpec);

        for (int i = 0; i < 4; ++i) {
            ImPlotSpec line;
            line.LineColor = ImVec4(0.15f, 0.78f, 0.28f, 1.0f);
            line.LineWeight = 3.5f;
            line.Flags = ImPlotItemFlags_NoLegend;
            const double x = snap.targetHz[i];
            ImPlot::PlotInfLines(hzBuf[i], &x, 1, line);
        }

        ImPlot::EndPlot();
    }
}

void DrawChecklistPhoto(ImDrawList* draw, ImVec2 a, ImVec2 b, unsigned tex, int srcW, int srcH, float dpi) {
    if (tex == 0 || srcW <= 0 || srcH <= 0) return;
    const float pad = 8.0f * dpi;
    const float availW = std::max(1.0f, b.x - a.x - pad * 2.0f);
    const float availH = std::max(1.0f, b.y - a.y - pad * 2.0f);
    const float aspect = static_cast<float>(srcW) / static_cast<float>(srcH);
    float w = availW;
    float h = w / aspect;
    if (h > availH) {
        h = availH;
        w = h * aspect;
    }
    const ImVec2 origin(a.x + (b.x - a.x - w) * 0.5f, a.y + (b.y - a.y - h) * 0.5f);
    draw->AddImage((ImTextureID)(intptr_t)tex, origin, ImVec2(origin.x + w, origin.y + h));
}

void DrawChecklistArrow(ImDrawList* draw, ImVec2 a, ImVec2 b, float dpi) {
    const float cy = (a.y + b.y) * 0.5f;
    const float pad = 4.0f * dpi;
    const float head = 11.0f * dpi;
    const float x0 = a.x + pad;
    const float x1 = b.x - pad;
    const ImU32 ink = IM_COL32(31, 111, 139, 255);
    draw->AddLine(ImVec2(x0, cy), ImVec2(x1 - head * 0.35f, cy), ink, 3.0f * dpi);
    draw->AddTriangleFilled(
        ImVec2(x1, cy),
        ImVec2(x1 - head, cy - head * 0.62f),
        ImVec2(x1 - head, cy + head * 0.62f),
        ink);
}

void DrawCenteredText(const char* text) {
    if (text == nullptr || text[0] == '\0') return;
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float originX = ImGui::GetCursorPosX();
    const char* line = text;
    while (*line) {
        const char* end = line;
        const char* lastSpace = nullptr;
        while (*end && *end != '\n') {
            if (*end == ' ') lastSpace = end;
            const int len = static_cast<int>(end - line + 1);
            char probe[256];
            if (len >= static_cast<int>(sizeof(probe))) break;
            memcpy(probe, line, static_cast<size_t>(len));
            probe[len] = '\0';
            if (ImGui::CalcTextSize(probe).x > avail && lastSpace != nullptr && lastSpace > line) {
                end = lastSpace;
                break;
            }
            ++end;
        }
        char buf[256];
        int len = static_cast<int>(end - line);
        while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\n')) --len;
        if (len >= static_cast<int>(sizeof(buf))) len = static_cast<int>(sizeof(buf)) - 1;
        memcpy(buf, line, static_cast<size_t>(len));
        buf[len] = '\0';
        const float width = ImGui::CalcTextSize(buf).x;
        const float shift = (avail - width) * 0.5f;
        if (shift > 0.0f) ImGui::SetCursorPosX(originX + shift);
        else ImGui::SetCursorPosX(originX);
        ImGui::TextUnformatted(buf);
        if (*end == '\n') ++end;
        else if (*end == ' ') ++end;
        else if (end == line) ++end;
        line = end;
    }
}

void DrawWrappedMarkedText(const char* lead, const char* marked, ImFont* boldFont) {
    float wordsW = 0.0f;
    const char* measure = lead ? lead : "";
    while (*measure) {
        const char* end = measure;
        while (*end && *end != ' ') ++end;
        if (*end == ' ') ++end;
        const int len = static_cast<int>(end - measure);
        if (len <= 0) break;
        char word[128];
        if (len < static_cast<int>(sizeof(word))) {
            memcpy(word, measure, static_cast<size_t>(len));
            word[len] = '\0';
            wordsW += ImGui::CalcTextSize(word).x;
        }
        measure = end;
    }
    float markW = 0.0f;
    if (marked != nullptr && marked[0] != '\0') {
        if (boldFont) ImGui::PushFont(boldFont, ImGui::GetFontSize());
        markW = ImGui::CalcTextSize(marked).x;
        if (boldFont) ImGui::PopFont();
    }
    const float avail = ImGui::GetContentRegionAvail().x;
    const float total = wordsW + markW;
    if (total > 0.0f && total < avail) {
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - total) * 0.5f);
    }
    const float regionRight = ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x;
    bool placed = false;

    auto wrapIfNeeded = [&](float width) {
        if (!placed) return;
        if (ImGui::GetCursorScreenPos().x + width <= regionRight) return;
        ImGui::NewLine();
    };

    const char* s = lead ? lead : "";
    while (*s) {
        const char* end = s;
        while (*end && *end != ' ') ++end;
        if (*end == ' ') ++end;
        const int len = static_cast<int>(end - s);
        if (len <= 0) break;
        char word[128];
        if (len >= static_cast<int>(sizeof(word))) {
            s = end;
            continue;
        }
        memcpy(word, s, static_cast<size_t>(len));
        word[len] = '\0';
        wrapIfNeeded(ImGui::CalcTextSize(word).x);
        ImGui::TextUnformatted(word);
        ImGui::SameLine(0.0f, 0.0f);
        placed = true;
        s = end;
    }

    if (marked != nullptr && marked[0] != '\0') {
        if (boldFont) ImGui::PushFont(boldFont, ImGui::GetFontSize());
        const ImVec2 size = ImGui::CalcTextSize(marked);
        if (boldFont) ImGui::PopFont();
        wrapIfNeeded(size.x + 8.0f);
        if (boldFont) ImGui::PushFont(boldFont, ImGui::GetFontSize());
        const ImVec2 p = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddRectFilled(
            ImVec2(p.x - 4.0f, p.y - 2.0f),
            ImVec2(p.x + size.x + 4.0f, p.y + size.y + 2.0f),
            IM_COL32(255, 226, 102, 255),
            4.0f);
        ImGui::TextUnformatted(marked);
        if (boldFont) ImGui::PopFont();
        ImGui::SameLine(0.0f, 0.0f);
        placed = true;
    }
    if (placed) ImGui::NewLine();
}

void BeginChecklistStep(const char* id, int step, const char* instruction, float dpi, ImFont* stepFont, float width) {
    ImGui::PushID(id);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f * dpi);
    ImGui::BeginChild("##panel", ImVec2(width, 0.0f),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize);
    char stepLabel[32];
    snprintf(stepLabel, sizeof(stepLabel), "Step %d.", step);
    ImGui::PushFont(stepFont, ImGui::GetStyle().FontSizeBase * 1.75f);
    ImGui::TextUnformatted(stepLabel);
    ImGui::PopFont();
    if (instruction != nullptr && instruction[0] != '\0') {
        ImGui::TextWrapped("%s", instruction);
        ImGui::Spacing();
    }
}

void EndChecklistStep(bool besideNext) {
    ImGui::EndChild();
    ImGui::PopStyleVar();
    ImGui::PopID();
    if (besideNext) ImGui::SameLine();
    else ImGui::Spacing();
}

ImVec2 ChecklistPictureSize(float dpi, int srcW, int srcH) {
    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    float h = 180.0f * dpi;
    if (srcW > 0 && srcH > 0) {
        h = avail * (static_cast<float>(srcH) / static_cast<float>(srcW));
        h = std::clamp(h, 140.0f * dpi, 320.0f * dpi);
    }
    return ImVec2(avail, h);
}

void DrawChecklistCard(ImDrawList* draw, ImVec2 a, ImVec2 b, bool ready, float dpi) {
    draw->AddRectFilled(a, b, IM_COL32(244, 247, 248, 255), 12.0f * dpi);
    draw->AddRect(a, b,
        ready ? IM_COL32(31, 111, 139, 255) : IM_COL32(190, 198, 204, 255),
        12.0f * dpi, 0, 2.0f);
}

void DrawChecklistStepper(int& current, const bool done[5], float dpi) {
    const char* names[5] = { "Dongle", "Switch", "Address", "Impedance", "Connect" };
    const int count = 5;
    const float radius = 14.0f * dpi;
    const float top = 6.0f * dpi;
    const float barH = top + radius * 2.0f + 8.0f * dpi + ImGui::GetTextLineHeight() + 8.0f * dpi;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float inset = 28.0f * dpi;
    const float span = std::max(1.0f, width - inset * 2.0f);
    const float left = origin.x + inset;
    const float cy = origin.y + top + radius;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddLine(ImVec2(left, cy), ImVec2(left + span, cy), IM_COL32(214, 219, 222, 255), 2.0f);

    const ImU32 doneFill = IM_COL32(198, 230, 190, 255);
    const ImU32 doneInk = IM_COL32(63, 145, 84, 255);
    const ImU32 futureFill = IM_COL32(255, 255, 255, 255);
    const ImU32 futureLine = IM_COL32(206, 210, 214, 255);

    for (int i = 0; i < count; ++i) {
        const float x = left + span * (static_cast<float>(i) / static_cast<float>(count - 1));
        const ImVec2 center(x, cy);
        const float hit = radius + 10.0f * dpi;
        ImGui::SetCursorScreenPos(ImVec2(x - hit, origin.y));
        ImGui::PushID(4100 + i);
        ImGui::InvisibleButton("##stepCircle", ImVec2(hit * 2.0f, barH));
        const bool hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemClicked()) current = i;
        ImGui::PopID();

        const bool on = current == i;
        const bool tick = done[i];
        draw->AddCircleFilled(center, radius, (tick || on) ? doneFill : futureFill);
        draw->AddCircle(center, radius, (tick || on) ? doneInk : futureLine, 0, 2.0f);
        if (tick) {
            draw->AddLine(ImVec2(center.x - 6.0f * dpi, center.y + 0.5f * dpi),
                ImVec2(center.x - 1.5f * dpi, center.y + 5.0f * dpi), doneInk, 2.2f);
            draw->AddLine(ImVec2(center.x - 1.5f * dpi, center.y + 5.0f * dpi),
                ImVec2(center.x + 6.5f * dpi, center.y - 4.5f * dpi), doneInk, 2.2f);
        }
        else if (on) {
            draw->AddCircleFilled(center, 4.0f * dpi, doneInk);
        }

        const ImVec2 labelSize = ImGui::CalcTextSize(names[i]);
        draw->AddText(ImVec2(x - labelSize.x * 0.5f, cy + radius + 8.0f * dpi),
            on ? IM_COL32(27, 42, 48, 255) : IM_COL32(120, 128, 134, 255), names[i]);
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + barH));
    ImGui::Dummy(ImVec2(width, 0.0f));
}

void DrawMacPortFields(UIManager& ui, float dpi, const char* scope, char parts[6][3], int& portIdx, float frameW) {
    static const char* kBoardMacs[] = {
        "FF:13:86:B0:2F:C0",
        "F3:AF:DA:59:AE:42",
        "E3:4E:0F:FE:9D:64",
        "C6:AB:5E:87:59:06",
        "EB:66:19:6F:3A:68",
        "FA:5C:43:80:1E:3C",
        "E0:35:90:17:3C:90",
        "C7:5F:52:DB:0A:56",
        "D9:72:66:E7:3A:EE",
        "EB:C6:09:5F:FB:0A",
    };
    static bool macSuggest = false;
    static int nextFocusTarget = -1;

    ImGui::PushID(scope);
    const float availW = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float macPortW = (frameW > 1.0f) ? std::min(frameW, availW) : availW;
    const float frameSpare = availW - macPortW;
    if (frameSpare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + frameSpare * 0.5f);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 6.0f * dpi);
    ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 3.0f * dpi);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(10.0f * dpi, 8.0f * dpi));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.11f, 0.22f, 0.29f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    ImGui::BeginChild("##macPortFrame", ImVec2(macPortW, 0.0f),
        ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize);

    ImGui::AlignTextToFramePadding();
    const bool popupLabels = scope != nullptr && std::strcmp(scope, "popup") == 0;
    if (popupLabels && ui.GameFont) ImGui::PushFont(ui.GameFont, ImGui::GetFontSize());
    ImGui::TextUnformatted(popupLabels ? "MAC:" : "MAC");
    if (popupLabels && ui.GameFont) ImGui::PopFont();
    ImGui::SameLine();

    bool macActive = false;
    {
        const float buttonWidth = 50.0f * dpi;
        const float spaceBetween = ImGui::GetStyle().ItemSpacing.x;
        const float rightEdgeX = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        const float buttonStartX = rightEdgeX - buttonWidth;
        const float currentX = ImGui::GetCursorPosX();
        const float availableForInputsAndColons = buttonStartX - spaceBetween - currentX;
        const float colonWidth = ImGui::CalcTextSize(":").x * dpi;
        const float totalColonsWidth = 5.0f * colonWidth;
        const float singleInputWidth = std::max(18.0f, (availableForInputsAndColons - totalColonsWidth) / 6.0f);

        for (int i = 0; i < 6; ++i) {
            if (i > 0) {
                ImGui::SameLine(0, 1.0f);
                ImGui::Text(":");
                ImGui::SameLine(0, 1.0f);
            }

            ImGui::SetNextItemWidth(singleInputWidth);
            ImGui::PushID(i);
            if (nextFocusTarget == i) {
                ImGui::SetKeyboardFocusHere(0);
                nextFocusTarget = -1;
            }

            const bool edited = ImGui::InputText("##mac", parts[i], 3, ImGuiInputTextFlags_CharsHexadecimal);
            if (ImGui::IsItemActive()) macActive = true;
            if (edited) macSuggest = true;
            if (edited && strlen(parts[i]) == 2 && i < 5) nextFocusTarget = i + 1;
            if (ImGui::IsItemActive() && ImGui::IsKeyPressed(ImGuiKey_Backspace, true) && i > 0) {
                if (strlen(parts[i]) == 0 && !edited) nextFocusTarget = i - 1;
            }
            ImGui::PopID();
        }

        ImGui::SameLine();
        ImGui::SetCursorPosX(buttonStartX);
        if (ImGui::Button("Clear", ImVec2(buttonWidth, 0))) {
            for (int i = 0; i < 6; ++i) parts[i][0] = '\0';
            nextFocusTarget = 0;
            macSuggest = false;
        }
    }
    if (macActive) macSuggest = true;

    std::string typedHex;
    for (int i = 0; i < 6; ++i) {
        for (const char* p = parts[i]; *p; ++p) {
            typedHex.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(*p))));
        }
    }
    if (macSuggest) {
        int shown = 0;
        for (const char* mac : kBoardMacs) {
            std::string compact;
            for (const char* p = mac; *p; ++p) {
                if (*p != ':') compact.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(*p))));
            }
            if (!typedHex.empty() && compact.rfind(typedHex, 0) != 0) continue;
            ImGui::PushID(mac);
            ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(0.94f, 0.97f, 0.98f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(0.84f, 0.92f, 0.95f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, ImVec4(0.75f, 0.86f, 0.90f, 1.0f));
            const bool chosen = ImGui::Selectable(mac, false, 0, ImVec2(0.0f, ImGui::GetFrameHeight()));
            const ImVec2 itemMin = ImGui::GetItemRectMin();
            const ImVec2 itemMax = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->AddRect(itemMin, itemMax, IM_COL32(27, 58, 75, 255), 4.0f, 0, 1.5f);
            ImGui::PopStyleColor(3);
            if (chosen) {
                int part = 0;
                int k = 0;
                for (const char* p = mac; *p && part < 6; ++p) {
                    if (*p == ':') continue;
                    parts[part][k++] = static_cast<char>(std::toupper(static_cast<unsigned char>(*p)));
                    if (k == 2) {
                        parts[part][2] = '\0';
                        ++part;
                        k = 0;
                    }
                }
                macSuggest = false;
            }
            ImGui::PopID();
            ++shown;
        }
        if (shown == 0) ImGui::TextDisabled("No matching address");
    }
    if (macSuggest && !macActive && ImGui::IsMouseReleased(ImGuiMouseButton_Left) && !ImGui::IsAnyItemHovered()) {
        macSuggest = false;
    }

    ImGui::Spacing();
    {
        const float buttonWidth = 50.0f * dpi;
        ImGui::AlignTextToFramePadding();
        if (popupLabels && ui.GameFont) ImGui::PushFont(ui.GameFont, ImGui::GetFontSize());
        ImGui::TextUnformatted(popupLabels ? "Port:" : "Port");
        if (popupLabels && ui.GameFont) ImGui::PopFont();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - buttonWidth - ImGui::GetStyle().ItemSpacing.x);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.5f);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.11f, 0.22f, 0.29f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.96f, 0.97f, 0.98f, 1.0f));
        ImGui::Combo("##Port_Combo", &portIdx, ProPortVectorGetter, &ui.availablePorts, static_cast<int>(ui.availablePorts.size()));
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        ImGui::SameLine();
        if (ImGui::Button("Refresh##Refresh", ImVec2(buttonWidth, 0))) ui.UpdateAvailablePorts();
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Rescan system serial channels");
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar(3);
    ImGui::PopID();
}

void DrawLessonNav(int& step, float dpi) {
    const char* names[3] = { "Flickering Boards", "EEG Signals", "SSVEP Detection" };
    const int count = 3;
    ImGui::PushFont(nullptr, ImGui::GetFontSize() * 1.4f);
    const float barH = std::max(56.0f * dpi, ImGui::GetTextLineHeight() + 18.0f * dpi);
    const float gap = 8.0f * dpi;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float width = std::max(1.0f, ImGui::GetContentRegionAvail().x);
    const float cell = (width - gap * (count - 1)) / count;
    ImDrawList* draw = ImGui::GetWindowDrawList();

    const ImU32 activeBg = IM_COL32(31, 111, 139, 255);
    const ImU32 idleBg = IM_COL32(231, 238, 241, 255);
    const ImU32 hoverBg = IM_COL32(214, 228, 234, 255);
    const ImU32 ink = IM_COL32(27, 58, 75, 255);

    for (int i = 0; i < count; ++i) {
        const ImVec2 a(origin.x + i * (cell + gap), origin.y);
        const ImVec2 b(a.x + cell, a.y + barH);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(3000 + i);
        ImGui::InvisibleButton("##lessonStep", ImVec2(cell, barH));
        const bool hovered = ImGui::IsItemHovered();
        if (hovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::IsItemClicked()) step = i;
        ImGui::PopID();

        const bool on = step == i;
        draw->AddRectFilled(a, b, on ? activeBg : (hovered ? hoverBg : idleBg), 12.0f * dpi);

        const ImVec2 nameSize = ImGui::CalcTextSize(names[i]);
        draw->AddText(
            ImVec2(a.x + (cell - nameSize.x) * 0.5f, a.y + (barH - nameSize.y) * 0.5f),
            on ? IM_COL32(255, 255, 255, 255) : ink,
            names[i]);
    }

    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + barH + ImGui::GetStyle().ItemSpacing.y));
    ImGui::Dummy(ImVec2(width, 0.0f));
    ImGui::PopFont();
}

bool DrawLessonChoice(const char* id, const char* label, bool on, float dpi) {
    if (on) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.44f, 0.55f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.50f, 0.62f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.36f, 0.46f, 1.0f));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    }
    const ImVec2 size(ImGui::CalcTextSize(label).x + 22.0f * dpi, ImGui::GetFrameHeight());
    const bool pressed = ImGui::Button(id, size);
    if (on) ImGui::PopStyleColor(4);
    return pressed;
}

void UIManager::DrawSignalSpectrumPanel() {
    ImGui::SetNextItemWidth(180.0f * m_dpiScale);
    ImGui::SliderFloat("SSVEP window", &SSVEPWindowDuration, 3.0f, 7.0f, "%.1f s");
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("SSVEP window duration");

    SSVEPDetectSnapshot snap;
    {
        std::lock_guard<std::mutex> lock(eegPlotMutex);
        snap = SSVEPDetect;
    }
    DrawSSVEPScoreGraph(snap);
}

bool RaceGlyph(ImGuiKey key, char& out) {
    if (key >= ImGuiKey_A && key <= ImGuiKey_Z) {
        out = static_cast<char>('A' + (key - ImGuiKey_A));
        return true;
    }
    if (key >= ImGuiKey_0 && key <= ImGuiKey_9) {
        out = static_cast<char>('0' + (key - ImGuiKey_0));
        return true;
    }
    if (key >= ImGuiKey_Keypad0 && key <= ImGuiKey_Keypad9) {
        out = static_cast<char>('0' + (key - ImGuiKey_Keypad0));
        return true;
    }
    switch (key) {
    case ImGuiKey_Space: out = ' '; return true;
    case ImGuiKey_Minus: case ImGuiKey_KeypadSubtract: out = '-'; return true;
    case ImGuiKey_Equal: case ImGuiKey_KeypadEqual: out = '='; return true;
    case ImGuiKey_Comma: out = ','; return true;
    case ImGuiKey_Period: case ImGuiKey_KeypadDecimal: out = '.'; return true;
    case ImGuiKey_Slash: case ImGuiKey_KeypadDivide: out = '/'; return true;
    case ImGuiKey_Semicolon: out = ';'; return true;
    case ImGuiKey_Apostrophe: out = '\''; return true;
    case ImGuiKey_GraveAccent: out = '`'; return true;
    case ImGuiKey_LeftBracket: out = '['; return true;
    case ImGuiKey_RightBracket: out = ']'; return true;
    case ImGuiKey_Backslash: out = '\\'; return true;
    case ImGuiKey_KeypadMultiply: out = '*'; return true;
    case ImGuiKey_KeypadAdd: out = '+'; return true;
    default: return false;
    }
}

std::string BuildTypeRacerText(int count, bool letters) {
    bool seen[128] = {};
    std::string alphabet;
    auto& input = InputManager::GetInstance();
    for (int i = 0; i < 4; ++i) {
        char glyph = 0;
        if (!RaceGlyph(input.GetKey(i), glyph) || glyph == ' ') continue;
        const unsigned char u = static_cast<unsigned char>(glyph);
        if (u < 128 && !seen[u]) {
            seen[u] = true;
            alphabet.push_back(glyph);
        }
    }
    if (alphabet.empty()) return {};

    if (count < 1) count = 1;
    if (count > 200) count = 200;
    static std::mt19937 rng{ std::random_device{}() };
    std::uniform_int_distribution<int> pick(0, static_cast<int>(alphabet.size()) - 1);
    std::uniform_int_distribution<int> wordLen(2, 6);
    std::string text;
    if (!letters) {
        for (int w = 0; w < count; ++w) {
            const int n = wordLen(rng);
            for (int k = 0; k < n; ++k) text.push_back(alphabet[static_cast<size_t>(pick(rng))]);
            if (w + 1 < count) text.push_back(' ');
        }
        return text;
    }
    int placed = 0;
    while (placed < count) {
        if (!text.empty() && text.back() != ' ') text.push_back(' ');
        int n = wordLen(rng);
        const int room = count - placed;
        if (n > room) n = room;
        if (n < 1) break;
        for (int k = 0; k < n; ++k) {
            text.push_back(alphabet[static_cast<size_t>(pick(rng))]);
            ++placed;
        }
    }
    return text;
}

bool TypeRacerHasLetters() {
    auto& input = InputManager::GetInstance();
    for (int i = 0; i < 4; ++i) {
        char glyph = 0;
        if (RaceGlyph(input.GetKey(i), glyph) && glyph != ' ') return true;
    }
    return false;
}

std::string TypeRacerLetterSig() {
    std::string sig;
    auto& input = InputManager::GetInstance();
    for (int i = 0; i < 4; ++i) {
        char glyph = 0;
        if (RaceGlyph(input.GetKey(i), glyph) && glyph != ' ') sig.push_back(glyph);
        sig.push_back('|');
    }
    return sig;
}

struct RaceCarOption {
    const char* name;
    const char* file;
};

static const RaceCarOption kRaceCars[] = {
    { "Racecar", "racecars/car.png" },
    { "Rocket", "racecars/rocket.png" },
    { "Horse", "racecars/horse.png" },
    { "Skateboard", "racecars/skateboard.png" },
    { "Sketch", "racecars/sketch.png" },
    { "UFO", "racecars/ufo.png" },
    { "Shark", "racecars/shark.png" },
    { "Helicopter", "racecars/helicopter.png" },
    { "CyberBike", "racecars/cyber.png" },
    { "Zomboni", "racecars/zomboni.png" },
    { "Broomstick", "racecars/broom.png" },
    { "Tank", "racecars/tank.png" },
    { "Meteor", "racecars/meteor.png" },
    { "Bicycle", "racecars/bicycle.png" },
    { "Toothless", "racecars/toothless.png" },
};
static constexpr int kRaceCarCount = 15;
static char gRaceRacerName[31] = "You";

static const char* RaceRacerName() {
    return gRaceRacerName[0] != '\0' ? gRaceRacerName : "You";
}

static int gRaceCarIndex = 0;
static unsigned gRaceCarTex[kRaceCarCount] = {};
static bool gRaceCarsLoaded = false;

void LoadRaceCars() {
    if (gRaceCarsLoaded) return;
    gRaceCarsLoaded = true;
    for (int i = 0; i < kRaceCarCount; ++i) {
        const std::string path = GetAssetPath(kRaceCars[i].file);
        std::error_code ec;
        if (std::filesystem::exists(path, ec))
            gRaceCarTex[i] = LoadComponentTexture(path.c_str());
    }
}

int CountBoardLetters(const std::string& text, int upto) {
    int n = 0;
    const int lim = std::min(upto, static_cast<int>(text.size()));
    for (int i = 0; i < lim; ++i) {
        if (text[static_cast<size_t>(i)] != ' ') ++n;
    }
    return n;
}

double LettersPerHour(int letters, double seconds) {
    if (seconds < 0.05) return 0.0;
    return static_cast<double>(letters) * 3600.0 / seconds;
}

int RaceScriptCount(int mode, int customLetters) {
    if (mode == 0) return 10;
    if (mode == 1) return 20;
    if (mode == 2) return 30;
    return customLetters;
}

void DrawRaceLengthBar(float dpi, int& scriptMode, int& customLetters, char* customBuf, size_t bufN) {
    const char* lengthNames[] = { "Short", "Medium", "Long", "Custom" };
    for (int i = 0; i < 4; ++i) {
        if (i > 0) ImGui::SameLine();
        const bool on = scriptMode == i;
        if (on) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.44f, 0.55f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.50f, 0.62f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.36f, 0.46f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::Button(lengthNames[i], ImVec2(96.0f * dpi, 0.0f))) scriptMode = i;
        if (on) ImGui::PopStyleColor(4);
    }
    if (scriptMode == 3) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(72.0f * dpi);
        ImGui::InputText("##raceCustomLen", customBuf, bufN, ImGuiInputTextFlags_CharsDecimal);
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            float typed = 0.0f;
            if (std::sscanf(customBuf, "%f", &typed) == 1) {
                int n = static_cast<int>(std::lround(static_cast<double>(typed)));
                if (n < 1) n = 1;
                if (n > 200) n = 200;
                customLetters = n;
            }
            snprintf(customBuf, bufN, "%d", customLetters);
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("letters");
    }
}

bool DrawRaceFinishPanel(float dpi, int letters, double seconds, double lph, int carIndex,
    const std::vector<double>& history, const char* actionLabel = "Race again") {
    const float availW = ImGui::GetContentRegionAvail().x;
    const float availH = ImGui::GetContentRegionAvail().y;
    const float gap = ImGui::GetStyle().ItemSpacing.x;
    const float againH = 36.0f * dpi;
    const float rowH = std::max(120.0f * dpi, availH - againH - ImGui::GetStyle().ItemSpacing.y);
    const float leftW = std::max(160.0f * dpi, (availW - gap) * 0.5f);
    const float rightW = std::max(120.0f * dpi, availW - leftW - gap);

    ImGui::BeginChild("##raceFinishLeft", ImVec2(leftW, rowH), ImGuiChildFlags_None);
    {
        const ImVec2 inner = ImGui::GetContentRegionAvail();
        const float linePx = std::max(1.0f, ImGui::GetTextLineHeightWithSpacing());
        const float imgW = std::min(168.0f * dpi, inner.x * 0.55f);
        const float imgH = imgW * (960.0f / 1280.0f);
        const float textRoom = std::max(linePx * 6.0f, inner.y - imgH);
        const float fontScale = std::min(4.2f, textRoom / (linePx * 6.0f));
        const bool carOk = carIndex >= 0 && carIndex < kRaceCarCount;
        const char* carName = carOk ? kRaceCars[carIndex].name : "Racer";
        const unsigned tex = carOk ? gRaceCarTex[carIndex] : 0;
        const float imgX = (inner.x - imgW) * 0.5f;
        const ImVec2 imgPos = ImGui::GetCursorScreenPos();
        const ImVec2 imgDraw(imgPos.x + imgX, imgPos.y);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(imgDraw, ImVec2(imgDraw.x + imgW, imgDraw.y + imgH), IM_COL32(255, 255, 255, 255), 8.0f);
        if (tex != 0) {
            dl->AddImage((ImTextureID)(intptr_t)tex, imgDraw, ImVec2(imgDraw.x + imgW, imgDraw.y + imgH),
                ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
        }
        ImGui::Dummy(ImVec2(inner.x, imgH));

        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * fontScale);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.16f, 0.33f, 0.55f, 1.0f));
        ImGui::TextUnformatted("Race complete");
        ImGui::PopStyleColor();
        ImGui::Text("Racer: %s", RaceRacerName());
        ImGui::Text("Racecar: %s", carName);
        ImGui::Text("Letters: %d", letters);
        const int mins = static_cast<int>(seconds / 60.0);
        const double secs = seconds - static_cast<double>(mins) * 60.0;
        ImGui::Text("Time: %d:%04.1f", mins, secs);
        ImGui::Text("Letter Per Hour (LPH): %d", static_cast<int>(std::lround(lph)));
        ImGui::PopFont();
    }
    ImGui::EndChild();

    ImGui::SameLine();
    ImGui::BeginChild("##raceFinishRight", ImVec2(rightW, rowH), ImGuiChildFlags_None);
    {
        const float plotH = ImGui::GetContentRegionAvail().y;
        const ImPlotFlags flags = ImPlotFlags_NoLegend | ImPlotFlags_NoMenus | ImPlotFlags_NoBoxSelect | ImPlotFlags_NoMouseText;
        if (ImPlot::BeginPlot("##raceSessionLph", ImVec2(-1.0f, plotH), flags)) {
            const int n = static_cast<int>(history.size());
            double yMax = 1.0;
            for (double v : history) yMax = std::max(yMax, v);
            ImPlot::SetupAxes("Races", "LPH");
            ImPlot::SetupAxesLimits(1.0, 5.0, 0.0, yMax * 1.2, ImPlotCond_Once);
            const double ticks[] = { 1, 2, 3, 4, 5 };
            const char* labels[] = { "1", "2", "3", "4", "5" };
            ImPlot::SetupAxisTicks(ImAxis_X1, ticks, 5, labels, false);
            if (n > 0) {
                std::vector<double> xs(static_cast<size_t>(n));
                for (int i = 0; i < n; ++i) xs[static_cast<size_t>(i)] = static_cast<double>(i + 1);
                ImPlotSpec spec;
                spec.Marker = ImPlotMarker_Circle;
                spec.MarkerSize = 4.0f;
                spec.LineWeight = 1.5f;
                spec.LineColor = ImVec4(0.12f, 0.44f, 0.55f, 1.0f);
                spec.MarkerFillColor = ImVec4(0.12f, 0.44f, 0.55f, 1.0f);
                ImPlot::PlotLine("LPH", xs.data(), history.data(), n, spec);
            }
            ImPlot::EndPlot();
        }
    }
    ImGui::EndChild();

    const ImVec2 againSize(160.0f * dpi, againH);
    const float spare = ImGui::GetContentRegionAvail().x - againSize.x;
    if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
    return ImGui::Button(actionLabel, againSize);
}

void DrawCarPlaceholder(ImDrawList* draw, ImVec2 pos, ImVec2 size, ImU32 color, unsigned texture) {
    if (texture != 0) {
        draw->AddImage((ImTextureID)(intptr_t)texture, pos, ImVec2(pos.x + size.x, pos.y + size.y),
            ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
        return;
    }
    draw->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), color, size.y * 0.35f);
    draw->AddRectFilled(
        ImVec2(pos.x + size.x * 0.28f, pos.y + size.y * 0.12f),
        ImVec2(pos.x + size.x * 0.72f, pos.y + size.y * 0.55f),
        IM_COL32(255, 255, 255, 180),
        3.0f);
}

void DrawTypeRacer(float dpi, ImFont* passageFont) {
    enum Phase { Idle, Countdown, Racing, Finished };
    static int phase = Idle;
    static double countEnd = 0.0;
    static double raceStart = 0.0;
    static std::string passage;
    static int cursor = 0;
    static bool paused = false;
    static double pauseBegan = 0.0;
    static int scriptMode = 1;
    static int customLetters = 10;
    static char customBuf[32] = "10";
    static int builtWords = -1;
    static int builtMode = -1;
    static std::string builtSig;
    static bool resultLogged = false;
    static double finishSeconds = 0.0;
    static int finishLetters = 0;
    static double finishLph = 0.0;
    static int finishCar = 0;
    static std::vector<double> sessionLph;
    static bool viewingStats = false;
    static unsigned goalTex = 0;
    static bool goalTried = false;
    LoadRaceCars();
    if (!goalTried) {
        goalTried = true;
        const std::string goalPath = GetAssetPath("racecars/goal.png");
        std::error_code goalEc;
        if (std::filesystem::exists(goalPath, goalEc)) goalTex = LoadComponentTexture(goalPath.c_str());
    }
    const bool byLetters = true;
    const int scriptWords = RaceScriptCount(scriptMode, customLetters);
    const std::string letterSig = TypeRacerLetterSig();
    if (phase == Idle) {
        if (!TypeRacerHasLetters()) {
            if (!passage.empty()) {
                passage.clear();
                cursor = 0;
            }
        }
        else if (passage.empty() || builtMode != scriptMode || builtWords != scriptWords || builtSig != letterSig) {
            passage = BuildTypeRacerText(scriptWords, byLetters);
            builtMode = scriptMode;
            builtWords = scriptWords;
            builtSig = letterSig;
            cursor = 0;
        }
    }

    const double now = glfwGetTime();
    const double clockNow = paused ? pauseBegan : now;
    if (!paused && phase == Countdown && now >= countEnd) {
        phase = Racing;
        raceStart = now;
    }
    if (!paused && phase == Racing && !passage.empty() && cursor >= static_cast<int>(passage.size())) {
        phase = Finished;
    }

    if (!paused && phase == Racing && cursor < static_cast<int>(passage.size())) {
        if (ImGui::IsKeyPressed(ImGuiKey_Backspace) && cursor > 0) {
            --cursor;
            while (cursor > 0 && passage[static_cast<size_t>(cursor)] == ' ') --cursor;
        }
        else if (passage[static_cast<size_t>(cursor)] != ' ') {
            auto& input = InputManager::GetInstance();
            ImGuiKey seen[4] = {};
            int nSeen = 0;
            for (int i = 0; i < 4; ++i) {
                const ImGuiKey key = input.GetKey(i);
                char glyph = 0;
                if (!RaceGlyph(key, glyph) || glyph == ' ') continue;
                bool dup = false;
                for (int j = 0; j < nSeen; ++j) if (seen[j] == key) dup = true;
                if (dup || !ImGui::IsKeyPressed(key)) continue;
                seen[nSeen++] = key;
                if (glyph == passage[static_cast<size_t>(cursor)]) {
                    ++cursor;
                    break;
                }
            }
        }
        while (cursor < static_cast<int>(passage.size()) && passage[static_cast<size_t>(cursor)] == ' ') ++cursor;
    }
    if (phase == Racing && !passage.empty() && cursor >= static_cast<int>(passage.size())) {
        phase = Finished;
    }
    if (phase == Finished && !resultLogged) {
        finishSeconds = std::max(0.0, clockNow - raceStart);
        finishLetters = CountBoardLetters(passage, static_cast<int>(passage.size()));
        finishLph = LettersPerHour(finishLetters, finishSeconds);
        finishCar = gRaceCarIndex;
        sessionLph.push_back(finishLph);
        resultLogged = true;
    }
    if (viewingStats) {
        if (DrawRaceFinishPanel(dpi, finishLetters, finishSeconds, finishLph, finishCar, sessionLph, "Back")) {
            viewingStats = false;
        }
        return;
    }
    if (phase == Finished) {
        if (DrawRaceFinishPanel(dpi, finishLetters, finishSeconds, finishLph, finishCar, sessionLph)) {
            passage = BuildTypeRacerText(scriptWords, byLetters);
            builtMode = scriptMode;
            builtWords = scriptWords;
            builtSig = letterSig;
            cursor = 0;
            paused = false;
            resultLogged = false;
            phase = Idle;
        }
        return;
    }

    DrawRaceLengthBar(dpi, scriptMode, customLetters, customBuf, sizeof(customBuf));
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    if (passageFont) ImGui::PushFont(passageFont, ImGui::GetFontSize());
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.82f, 0.12f, 0.12f, 1.0f));
    ImGui::TextUnformatted("Racer:");
    ImGui::PopStyleColor();
    if (passageFont) ImGui::PopFont();
    ImGui::SameLine();
    ImGui::SetNextItemWidth(220.0f * dpi);
    ImGui::InputText("##raceRacerName", gRaceRacerName, sizeof(gRaceRacerName));
    if (gRaceRacerName[0] == '\0') {
        std::snprintf(gRaceRacerName, sizeof(gRaceRacerName), "You");
    }
    {
        const ImVec2 box = ImGui::GetItemRectMin();
        const ImVec2 pad = ImGui::GetStyle().FramePadding;
        const ImVec2 nameSize = ImGui::CalcTextSize(gRaceRacerName);
        const float underlineY = box.y + pad.y + nameSize.y;
        ImGui::GetWindowDrawList()->AddLine(
            ImVec2(box.x + pad.x, underlineY),
            ImVec2(box.x + pad.x + nameSize.x, underlineY),
            IM_COL32(20, 20, 20, 255),
            1.0f * dpi);
    }
    ImGui::Spacing();
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.16f, 0.33f, 0.55f, 1.0f));
    if (paused) ImGui::TextUnformatted("Paused");
    else if (phase == Racing) ImGui::TextUnformatted("Go!");
    else if (phase == Finished) ImGui::TextUnformatted("Race complete");
    else ImGui::TextUnformatted("The race is about to start!");
    ImGui::PopStyleColor();

    const float statusW = 280.0f * dpi;
    const float statusH = 54.0f * dpi;
    const float statsH = 28.0f * dpi;
    ImGui::SameLine(std::max(statusW + 12.0f * dpi, ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - statusW));
    if (ImGui::Button("Stats", ImVec2(statusW, statsH))) viewingStats = true;
    ImGui::SetCursorPosX(std::max(statusW + 12.0f * dpi, ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - statusW));
    const ImVec2 statusPos = ImGui::GetCursorScreenPos();
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddRect(statusPos, ImVec2(statusPos.x + statusW, statusPos.y + statusH), IM_COL32(20, 20, 20, 255), 0.0f, 0, 2.0f);
    const char* status = paused ? "Paused" : ((phase == Racing || phase == Finished) ? "Type!" : "Get ready to race!");
    draw->AddText(ImVec2(statusPos.x + 12.0f * dpi, statusPos.y + 16.0f * dpi), IM_COL32(20, 20, 20, 255), status);
    int showSeconds = 3;
    if (phase == Countdown) showSeconds = std::max(0, static_cast<int>(std::ceil(countEnd - clockNow)));
    else if (phase == Racing || phase == Finished) showSeconds = 0;
    char clock[16];
    snprintf(clock, sizeof(clock), ":%02d", showSeconds);
    const ImVec2 clockSize = ImGui::CalcTextSize(clock);
    draw->AddText(ImVec2(statusPos.x + statusW - clockSize.x - 12.0f * dpi, statusPos.y + 14.0f * dpi),
        IM_COL32(20, 20, 20, 255), clock);
    ImGui::Dummy(ImVec2(statusW, statusH));

    const float trackW = ImGui::GetContentRegionAvail().x;
    const float carW = 168.0f * dpi;
    const float carH = carW * (960.0f / 1280.0f);
    const float laneH = carH + 4.0f * dpi;
    const float labelW = std::max(48.0f * dpi, ImGui::CalcTextSize(RaceRacerName()).x + 8.0f * dpi);
    const float elapsed = (phase == Racing) ? static_cast<float>(clockNow - raceStart) : 0.0f;
    const float player = passage.empty() ? 0.0f : static_cast<float>(cursor) / static_cast<float>(passage.size());
    const int typedLetters = CountBoardLetters(passage, cursor);
    const int lph = static_cast<int>(std::lround(LettersPerHour(typedLetters, elapsed)));

    ImGui::TextUnformatted(RaceRacerName());
    ImGui::SameLine(labelW);
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const float lineY = origin.y + laneH * 0.78f;
    const float lineR = origin.x + trackW - labelW;
    const float goalW = carH * 1.2f;
    const float goalH = carH;
    const float goalX = lineR - goalW;
    for (float x = origin.x; x < goalX; x += 14.0f * dpi) {
        draw->AddLine(ImVec2(x, lineY), ImVec2(std::min(goalX, x + 8.0f * dpi), lineY), IM_COL32(210, 190, 90, 255), 1.5f);
    }
    const float travel = std::max(0.0f, goalX - origin.x - carW - 8.0f * dpi);
    const unsigned carTex = (gRaceCarIndex >= 0 && gRaceCarIndex < kRaceCarCount) ? gRaceCarTex[gRaceCarIndex] : 0;
    DrawCarPlaceholder(draw, ImVec2(origin.x + travel * player, origin.y), ImVec2(carW, carH),
        IM_COL32(120, 170, 70, 255), carTex);
    if (goalTex != 0) {
        draw->AddImage((ImTextureID)(intptr_t)goalTex, ImVec2(goalX, origin.y), ImVec2(goalX + goalW, origin.y + goalH),
            ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
    }
    char wpmBuf[16];
    snprintf(wpmBuf, sizeof(wpmBuf), "%d LPH", lph);
    const ImVec2 wpmSize = ImGui::CalcTextSize(wpmBuf);
    draw->AddText(ImVec2(goalX - wpmSize.x - 8.0f * dpi, origin.y + 4.0f * dpi), IM_COL32(90, 110, 140, 255), wpmBuf);
    ImGui::Dummy(ImVec2(trackW - labelW, laneH));

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.95f, 0.96f, 0.98f, 1.0f));
        if (passageFont) ImGui::PushFont(passageFont, ImGui::GetStyle().FontSizeBase * 2.2f);
    ImGui::BeginChild("##racePassage", ImVec2(0.0f, 320.0f * dpi), ImGuiChildFlags_Borders);
    if (passage.empty()) {
        ImGui::TextDisabled("Set a letter on a flickering board, then press Start.");
    }
    else {
        const float wrap = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;
        for (int i = 0; i < static_cast<int>(passage.size()); ++i) {
            char one[2] = { passage[static_cast<size_t>(i)], '\0' };
            const ImVec2 sz = ImGui::CalcTextSize(one);
            if (ImGui::GetCursorPosX() + sz.x > wrap && one[0] != ' ') ImGui::NewLine();
            ImVec4 col(0.62f, 0.66f, 0.72f, 1.0f);
            if (i < cursor) col = ImVec4(0.08f, 0.08f, 0.08f, 1.0f);
            else if (i == cursor && phase == Racing && !paused) col = ImVec4(0.10f, 0.35f, 0.75f, 1.0f);
            ImGui::TextColored(col, "%s", one);
            ImGui::SameLine(0.0f, 0.0f);
        }
    }
    if (passageFont) ImGui::PopFont();
    ImGui::EndChild();
    ImGui::PopStyleColor();

    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(1, 1, 1, 1));
    ImGui::BeginChild("##raceInput", ImVec2(-1.0f, ImGui::GetFrameHeight() + 16.0f * dpi), ImGuiChildFlags_Borders);
    if (phase == Idle || phase == Countdown) {
        ImGui::TextDisabled("Type the above text here when the race begins");
    }
    else {
        ImGui::TextUnformatted(passage.substr(0, static_cast<size_t>(cursor)).c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor();

    const ImVec2 raceButton(140.0f * dpi, 36.0f * dpi);
    const bool showPause = phase == Countdown || phase == Racing;
    const float buttonGroupW = (phase != Idle && showPause)
        ? raceButton.x * 2.0f + ImGui::GetStyle().ItemSpacing.x
        : raceButton.x;
    const float buttonSpare = ImGui::GetContentRegionAvail().x - buttonGroupW;
    if (buttonSpare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + buttonSpare * 0.5f);
    if (phase == Idle) {
        ImGui::BeginDisabled(!TypeRacerHasLetters());
        if (ImGui::Button("Start", raceButton)) {
            if (passage.empty() || builtMode != scriptMode || builtWords != scriptWords || builtSig != letterSig) {
                passage = BuildTypeRacerText(scriptWords, byLetters);
                builtMode = scriptMode;
                builtWords = scriptWords;
                builtSig = letterSig;
            }
            cursor = 0;
            paused = false;
            resultLogged = false;
            if (!passage.empty()) {
                phase = Countdown;
                countEnd = glfwGetTime() + 3.0;
            }
        }
        ImGui::EndDisabled();
    }
    else {
        if (phase == Countdown || phase == Racing) {
            if (ImGui::Button(paused ? "Resume" : "Pause", raceButton)) {
                if (!paused) {
                    paused = true;
                    pauseBegan = now;
                }
                else {
                    const double held = now - pauseBegan;
                    countEnd += held;
                    raceStart += held;
                    paused = false;
                }
            }
            ImGui::SameLine();
        }
        if (ImGui::Button("Reset", raceButton)) {
            passage = BuildTypeRacerText(scriptWords, byLetters);
            builtMode = scriptMode;
            builtWords = scriptWords;
            builtSig = letterSig;
            cursor = 0;
            paused = false;
            resultLogged = false;
            phase = Idle;
        }
    }
}

void DrawRaceCarPicker(float dpi) {
    LoadRaceCars();
    const float cardW = 210.0f * dpi;
    const float imgH = cardW * (960.0f / 1280.0f);
    const float gap = 14.0f * dpi;
    const float labelH = ImGui::GetTextLineHeight() + 10.0f * dpi;
    const float rowH = imgH + labelH + gap;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    float right = ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - ImGui::GetStyle().WindowPadding.x;
    if (ImGui::GetScrollMaxY() > 0.0f) right -= ImGui::GetStyle().ScrollbarSize;
    const float innerW = std::max(cardW, right - origin.x);
    float x = 0.0f;
    float y = 0.0f;
    for (int i = 0; i < kRaceCarCount; ++i) {
        if (x > 0.0f && x + cardW > innerW) {
            x = 0.0f;
            y += rowH;
        }
        ImGui::SetCursorScreenPos(ImVec2(origin.x + x, origin.y + y));
        ImGui::PushID(i);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("pick", ImVec2(cardW, imgH + labelH));
        if (ImGui::IsItemClicked()) gRaceCarIndex = i;
        const bool selected = gRaceCarIndex == i;
        const bool hovered = ImGui::IsItemHovered();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 imgMax(pos.x + cardW, pos.y + imgH);
        dl->AddRectFilled(pos, imgMax, IM_COL32(255, 255, 255, 255), 8.0f);
        if (gRaceCarTex[i] != 0) {
            dl->AddImage((ImTextureID)(intptr_t)gRaceCarTex[i], pos, imgMax,
                ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, 255));
        }
        const ImU32 border = selected ? IM_COL32(31, 111, 139, 255)
            : (hovered ? IM_COL32(120, 150, 170, 255) : IM_COL32(190, 196, 204, 255));
        dl->AddRect(pos, imgMax, border, 8.0f, 0, selected ? 3.0f : 1.5f);
        const ImVec2 nameSize = ImGui::CalcTextSize(kRaceCars[i].name);
        dl->AddText(ImVec2(pos.x + (cardW - nameSize.x) * 0.5f, pos.y + imgH + 4.0f * dpi),
            IM_COL32(30, 40, 50, 255), kRaceCars[i].name);
        ImGui::PopID();
        x += cardW + gap;
    }
    ImGui::SetCursorScreenPos(ImVec2(origin.x, origin.y + y + imgH + labelH));
    ImGui::Dummy(ImVec2(1.0f, 1.0f));
}

#ifdef __APPLE__
// Layout is designed at 1280x720. Scale it to the current window, which opens
// at the monitor work area, so a larger or higher-resolution screen gets a
// larger interface and a smaller window keeps every part on screen.
void FitAppleLayoutToWindow(GLFWwindow* window, float& dpiScale) {
    static ImGuiStyle baseStyle;
    static bool haveBase = false;
    if (!haveBase) {
        baseStyle = ImGui::GetStyle();
        haveBase = true;
    }

    int w = 0, h = 0;
    if (window) glfwGetWindowSize(window, &w, &h);
    float fit = 1.0f;
    if (w > 0 && h > 0) {
        fit = std::min(static_cast<float>(w) / 1280.0f, static_cast<float>(h) / 720.0f);
        fit = std::clamp(fit, 0.6f, 2.5f);
    }

    ImGuiStyle& style = ImGui::GetStyle();
    style = baseStyle;
    if (fit != 1.0f) style.ScaleAllSizes(fit);
    style.FontScaleMain = fit;
    dpiScale = fit;
}
#endif

void UIManager::RenderUI() {
#ifdef __APPLE__
    FitAppleLayoutToWindow(window, m_dpiScale);
#endif
    const int refresh = monitorRefreshHz.load();

    unsigned int patternTex = 0;
    unsigned int patternInvTex = 0;
    if (SSVEPPatternMode == 2) {
        patternTex = checkerboardTextureID;
        patternInvTex = checkerboardInvTextureID;
    }
    else if (SSVEPPatternMode == 1) {
        patternTex = qrCodeTextureID;
        patternInvTex = qrCodeInvTextureID;
    }

    if (SSVEPTestMode) {
        signalTabActive.store(false);
        // Pass m_swapInterval as the new final argument here
        if (DrawSSVEPTestScreen(m_dpiScale, SSVEPKeyFont, SSVEPBoardLayout,
            SSVEPTestSeq, SSVEPTestSeqLen, &SSVEPTestIndex, &SSVEPTestCorrect,
            SSVEPTestHit, &SSVEPTestDone, refresh, SSVEPFrame, patternTex, patternInvTex,
            ssvepFlickerPaused.load())) {
            SSVEPTestMode = false;
            LeaveSSVEPTestFullscreen(window, m_preTestX, m_preTestY, m_preTestW, m_preTestH, m_swapInterval);
        }
        return;
    }

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImGui::GetIO().DisplaySize);

    ImGui::Begin("Main Dashboard", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
    signalTabActive.store(false);

    float totalWidth = ImGui::GetContentRegionAvail().x;

    // ==========================================
    // HEADER
    // ==========================================
    static bool openMacPortPopup = false;
    const float headerTop = ImGui::GetCursorPosY();
    ImFont* titleFont = nullptr;
    if (fonts.find(32) != fonts.end()) titleFont = fonts[32];
    if (titleFont) ImGui::PushFont(titleFont);
    const float titleH = ImGui::GetTextLineHeight();
    if (titleFont) ImGui::PopFont();

    const float menuSize = titleH;
    ImGui::InvisibleButton("##NavMenuBtn", ImVec2(menuSize, menuSize));
    const bool menuHovered = ImGui::IsItemHovered();
    if (menuHovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
    if (ImGui::IsItemClicked()) {
        ImGui::OpenPopup("##AppNavMenu");
        navMenuX = ImGui::GetItemRectMin().x;
        navMenuY = ImGui::GetItemRectMax().y + 4.0f * m_dpiScale;
    }
    {
        const ImVec2 a = ImGui::GetItemRectMin();
        const ImVec2 b = ImGui::GetItemRectMax();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        if (menuHovered) {
            draw->AddRectFilled(a, b, IM_COL32(214, 228, 234, 255), 6.0f * m_dpiScale);
        }
        if (menuIconTex != 0) {
            const float pad = 4.0f * m_dpiScale;
            draw->AddImage((ImTextureID)(intptr_t)menuIconTex,
                ImVec2(a.x + pad, a.y + pad), ImVec2(b.x - pad, b.y - pad));
        }
        else {
            const float padX = menuSize * 0.22f;
            const float thick = std::max(2.0f, 2.4f * m_dpiScale);
            const ImU32 ink = IM_COL32(27, 58, 75, 255);
            for (int i = 0; i < 3; ++i) {
                const float y = a.y + menuSize * (0.30f + 0.20f * static_cast<float>(i));
                draw->AddLine(ImVec2(a.x + padX, y), ImVec2(b.x - padX, y), ink, thick);
            }
        }
    }
    if (menuHovered) ImGui::SetTooltip("Menu");

    ImGui::SameLine();
    ImGui::SetCursorPosY(headerTop);
    if (titleFont) ImGui::PushFont(titleFont);
    ImGui::Text("Ganglion SSVEP");
    if (titleFont) ImGui::PopFont();
    ImGui::SameLine(0.0f, 10.0f * m_dpiScale);
    {
        const float radius = 7.0f * m_dpiScale;
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddCircleFilled(
            ImVec2(origin.x + radius, origin.y + titleH * 0.5f),
            radius,
            isConnected ? IM_COL32(46, 160, 67, 255) : IM_COL32(160, 166, 172, 255));
        ImGui::Dummy(ImVec2(radius * 2.0f, titleH));
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(isConnected ? "Connected" : "Disconnected");
        }
    }
    const float headerBtnW = 150.0f * m_dpiScale;
    const char* detectLabel = "SSVEP detection";
    const char* hudLabel = "HUD Mode";
    const float detectW = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
        + ImGui::CalcTextSize(detectLabel).x;
    const float hudW = ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x
        + ImGui::CalcTextSize(hudLabel).x;
    const float detectGap = 10.0f * m_dpiScale;
    ImGui::SameLine();
    ImGui::SetCursorPosX(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x
        - headerBtnW - detectGap - detectW - detectGap - hudW);
    ImGui::SetCursorPosY(headerTop + std::max(0.0f, (titleH - ImGui::GetFrameHeight()) * 0.5f));
    bool hudOn = hudOverlay.IsActive();
    if (ImGui::Checkbox(hudLabel, &hudOn)) {
        if (hudOn) {
            float monitorW = 1920.0f;
            float monitorH = 1080.0f;
            GetContainingMonitorSize(window, &monitorW, &monitorH);
            EnsureSSVEPBoardLayout(SSVEPBoardLayout, SSVEPBoardLayoutInit, monitorW, monitorH, m_dpiScale);
            hudOverlay.Enter(window, SSVEPBoardLayout);
        }
        else hudOverlay.Leave();
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Show the flickering boards over the desktop. Same as HUD Mode in SSVEP, Boards.");
    }
    ImGui::SameLine(0.0f, detectGap);
    ImGui::SetCursorPosY(headerTop + std::max(0.0f, (titleH - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::Checkbox(detectLabel, &ssvepDetectionEnabled);
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Uncheck to stop SSVEP detection. Detection pauses the flickering boards for a few seconds.");
    }
    ImGui::SameLine(0.0f, detectGap);
    ImGui::SetCursorPosY(headerTop);
    if (ImGui::Button("Connect", ImVec2(headerBtnW, titleH))) {
        openMacPortPopup = true;
    }
    ImGui::Separator();
    ImGui::Spacing();

    const ImGuiWindowFlags panelScrollFlags = ImGuiWindowFlags_HorizontalScrollbar;
    const float railW = 46.0f * m_dpiScale;

    ImGui::BeginChild("SideRail", ImVec2(railW, 0), true,
        ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    {
        const char* sideNames[3] = { "Board", "SSVEP", "Game" };
        const char* sideIds[3] = { "##BoardTab", "##SSVEPTab", "##GameTab" };
        const float gap = ImGui::GetStyle().ItemSpacing.y;
        const float availH = ImGui::GetContentRegionAvail().y;
        const float btnH = std::max(72.0f * m_dpiScale, (availH - gap * 2.0f) / 3.0f);
        const float lineH = ImGui::GetTextLineHeight();
        for (int tab = 0; tab < 3; ++tab) {
            const bool selected = sideTab == tab;
            if (selected) {
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.44f, 0.55f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.50f, 0.62f, 1.0f));
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.10f, 0.36f, 0.46f, 1.0f));
            }
            if (ImGui::Button(sideIds[tab], ImVec2(-1.0f, btnH))) sideTab = tab;
            if (ImGui::IsItemHovered()) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            if (selected) ImGui::PopStyleColor(3);

            const ImVec2 rectMin = ImGui::GetItemRectMin();
            const ImVec2 rectMax = ImGui::GetItemRectMax();
            int letterCount = 0;
            for (const char* p = sideNames[tab]; *p; ++p) ++letterCount;
            float textY = rectMin.y + (rectMax.y - rectMin.y - letterCount * lineH) * 0.5f;
            const ImU32 letterCol = selected ? IM_COL32(255, 255, 255, 255) : IM_COL32(27, 58, 75, 255);
            for (const char* p = sideNames[tab]; *p; ++p) {
                char one[2] = { *p, '\0' };
                const ImVec2 size = ImGui::CalcTextSize(one);
                ImGui::GetWindowDrawList()->AddText(
                    ImVec2(rectMin.x + (rectMax.x - rectMin.x - size.x) * 0.5f, textY),
                    letterCol, one);
                textY += lineH;
            }
        }
    }
    ImGui::EndChild();
    ImGui::SameLine();

    if (sideTab == 0) {
        ImGui::BeginChild("BoardDrawer", ImVec2(0, 0), true, panelScrollFlags);
        if (ImGui::BeginTabBar("BoardTabs")) {
            const ImGuiTabItemFlags checklistFlags = (selectBoardTab && boardTab == 0) ? ImGuiTabItemFlags_SetSelected : 0;
            const ImGuiTabItemFlags impedanceFlags = (selectBoardTab && boardTab == 1) ? ImGuiTabItemFlags_SetSelected : 0;
            if (selectBoardTab) selectBoardTab = false;
            if (ImGui::BeginTabItem("Checklist", nullptr, checklistFlags)) {
                boardTab = 0;
                ImGui::BeginChild("ChecklistSteps", ImVec2(0, 0));
                static bool stepPassed[5] = {};
                static bool impedanceOk = false;

                bool macReady = true;
                for (int i = 0; i < 6; ++i) {
                    if (strlen(macParts[i]) != 2) macReady = false;
                }
                const bool portReady = !availablePorts.empty()
                    && selectedPortIdx >= 0
                    && selectedPortIdx < static_cast<int>(availablePorts.size())
                    && availablePorts[static_cast<size_t>(selectedPortIdx)] != "No Dongle Found";
                if (isCheckingImpedance) {
                    bool allUnder = true;
                    for (int i = 0; i < 5; ++i) {
                        if (!(currentImpedances[i] < 150.0f)) allUnder = false;
                    }
                    if (allUnder) impedanceOk = true;
                }
                const bool stepDone[5] = {
                    stepPassed[0],
                    stepPassed[1],
                    stepPassed[2] || (macReady && portReady),
                    stepPassed[3] || impedanceOk,
                    stepPassed[4] || isConnected
                };
                if (checklistStep < 0) checklistStep = 0;
                if (checklistStep > 4) checklistStep = 4;
                DrawChecklistStepper(checklistStep, stepDone, m_dpiScale);

                const float nextH = 40.0f * m_dpiScale;
                const float footer = (checklistStep < 4)
                    ? nextH + ImGui::GetStyle().ItemSpacing.y
                    : 0.0f;
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, 12.0f * m_dpiScale);
                ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 1.0f);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(16.0f * m_dpiScale, 14.0f * m_dpiScale));
                ImGui::BeginChild("##checklistCard", ImVec2(0.0f, -footer), ImGuiChildFlags_Borders);

                static float checklistContentH[5] = {};
                const float checklistAvailH = ImGui::GetContentRegionAvail().y;
                if (checklistContentH[checklistStep] > 1.0f
                    && checklistAvailH > checklistContentH[checklistStep]) {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY()
                        + (checklistAvailH - checklistContentH[checklistStep]) * 0.5f);
                }
                const float checklistStartY = ImGui::GetCursorPosY();

                if (checklistStep == 0) {
                    DrawCenteredText("Plug the dongle into your PC port.");
                    ImGui::Spacing();
                    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                    const float boxW = std::min(avail, 520.0f * m_dpiScale);
                    const float spare = avail - boxW;
                    if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
                    ImGui::BeginChild("##donglePic",
                        ImVec2(boxW, 0.0f), ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysAutoResize);
                    const ImVec2 picture = ChecklistPictureSize(m_dpiScale, donglePhotoW, donglePhotoH);
                    ImGui::Dummy(picture);
                    const ImVec2 a = ImGui::GetItemRectMin();
                    const ImVec2 b = ImGui::GetItemRectMax();
                    ImDrawList* draw = ImGui::GetWindowDrawList();
                    DrawChecklistCard(draw, a, b, false, m_dpiScale);
                    DrawChecklistPhoto(draw, a, b, donglePhotoTex, donglePhotoW, donglePhotoH, m_dpiScale);
                    ImGui::EndChild();
                }
                else if (checklistStep == 1) {
                    DrawCenteredText("Turn the board switch on.");
                    ImGui::Spacing();
                    const float dpi = m_dpiScale;
                    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                    const float arrowCol = 52.0f * dpi;
                    const float gap = 8.0f * dpi;
                    const float rowW = std::min(avail, 760.0f * dpi);
                    const float cardW = std::max(72.0f * dpi, (rowW - arrowCol - gap * 2.0f) * 0.5f);
                    auto pictureHeight = [&](int srcW, int srcH) {
                        float h = 180.0f * dpi;
                        if (srcW > 0 && srcH > 0) {
                            h = cardW * (static_cast<float>(srcH) / static_cast<float>(srcW));
                            h = std::clamp(h, 140.0f * dpi, 280.0f * dpi);
                        }
                        return h;
                    };
                    const float picH = std::max(
                        pictureHeight(bleSwitchW, bleSwitchH),
                        pictureHeight(bleBlinkW, bleBlinkH));
                    const float used = cardW * 2.0f + arrowCol + gap * 2.0f;
                    const float spare = avail - used;
                    if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);

                    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
                    auto drawPhotoCard = [&](const char* id, unsigned tex, int srcW, int srcH) {
                        ImGui::BeginChild(id, ImVec2(cardW, picH), ImGuiChildFlags_None);
                        const ImVec2 a = ImGui::GetWindowPos();
                        const ImVec2 b(a.x + cardW, a.y + picH);
                        ImDrawList* draw = ImGui::GetWindowDrawList();
                        DrawChecklistCard(draw, a, b, false, dpi);
                        DrawChecklistPhoto(draw, a, b, tex, srcW, srcH, dpi);
                        ImGui::Dummy(ImVec2(cardW, picH));
                        ImGui::EndChild();
                    };

                    drawPhotoCard("##switchPic", bleSwitchTex, bleSwitchW, bleSwitchH);
                    ImGui::SameLine(0.0f, gap);
                    ImGui::BeginChild("##switchArrow", ImVec2(arrowCol, picH), ImGuiChildFlags_None);
                    {
                        const ImVec2 a = ImGui::GetWindowPos();
                        DrawChecklistArrow(ImGui::GetWindowDrawList(), a, ImVec2(a.x + arrowCol, a.y + picH), dpi);
                        ImGui::Dummy(ImVec2(arrowCol, picH));
                    }
                    ImGui::EndChild();
                    ImGui::SameLine(0.0f, gap);
                    drawPhotoCard("##blinkPic", bleBlinkTex, bleBlinkW, bleBlinkH);
                    ImGui::PopStyleVar();
                }
                else if (checklistStep == 2) {
                    DrawCenteredText("Type the MAC address printed on the board, then choose the dongle.");
                    ImGui::Spacing();
                    const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                    float imageW = 220.0f * m_dpiScale;
                    if (imageW * 2.0f > avail) imageW = avail * 0.5f;
                    const float imageH = imageW * (241.0f / 250.0f);
                    const float imageSpare = (avail - imageW) * 0.5f;
                    if (imageSpare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + imageSpare);
                    if (macHelpTextureID != 0) {
                        ImGui::Image((void*)(intptr_t)macHelpTextureID, ImVec2(imageW, imageH));
                    }
                    else {
                        ImGui::Dummy(ImVec2(imageW, imageH));
                    }
                    ImGui::Spacing();
                    DrawMacPortFields(*this, m_dpiScale, "step", macParts, selectedPortIdx, imageW * 2.0f);
                    snprintf(macAddress, sizeof(macAddress), "%s:%s:%s:%s:%s:%s",
                        macParts[0], macParts[1], macParts[2], macParts[3], macParts[4], macParts[5]);
                }
                else if (checklistStep == 3) {
                    {
                        const char* before = "Open ";
                        const char* link = "Impedance Check";
                        const char* after = ". Adjust each electrode until ";
                        const char* marked = "Impedance <= 150 k\xCE\xA9";
                        const float padX = 8.0f * m_dpiScale;
                        const float padY = 3.0f * m_dpiScale;
                        if (GameFont) ImGui::PushFont(GameFont, ImGui::GetFontSize());
                        const float markW = ImGui::CalcTextSize(marked).x + padX * 2.0f;
                        const float linkW = ImGui::CalcTextSize(link).x + padX * 2.0f;
                        if (GameFont) ImGui::PopFont();
                        const float total = ImGui::CalcTextSize(before).x + linkW
                            + ImGui::CalcTextSize(after).x + markW;
                        const float avail = ImGui::GetContentRegionAvail().x;
                        if (total < avail) {
                            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (avail - total) * 0.5f);
                        }
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(before);
                        ImGui::SameLine(0.0f, 0.0f);
                        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(padX, padY));
                        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 6.0f * m_dpiScale);
                        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.44f, 0.55f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.16f, 0.52f, 0.64f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.09f, 0.34f, 0.44f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                        if (GameFont) ImGui::PushFont(GameFont, ImGui::GetFontSize());
                        if (ImGui::Button(link)) {
                            sideTab = 0;
                            boardTab = 1;
                            selectBoardTab = true;
                        }
                        if (GameFont) ImGui::PopFont();
                        ImGui::PopStyleColor(4);
                        ImGui::PopStyleVar(2);
                        ImGui::SameLine(0.0f, 0.0f);
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(after);
                        ImGui::SameLine(0.0f, 0.0f);
                        if (GameFont) ImGui::PushFont(GameFont, ImGui::GetFontSize());
                        const ImVec2 markSize = ImGui::CalcTextSize(marked);
                        const ImVec2 markPos = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddRectFilled(
                            ImVec2(markPos.x, markPos.y - 1.0f),
                            ImVec2(markPos.x + markSize.x + padX * 2.0f, markPos.y + markSize.y + 2.0f),
                            IM_COL32(255, 226, 102, 255),
                            4.0f);
                        ImGui::SetCursorScreenPos(ImVec2(markPos.x + padX, markPos.y));
                        ImGui::TextUnformatted(marked);
                        if (GameFont) ImGui::PopFont();
                    }
                    ImGui::Spacing();
                    if (impedanceGuideTex != 0 && impedanceGuideW > 0 && impedanceGuideH > 0) {
                        const float avail = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                        const float imageW = std::min(avail, 420.0f * m_dpiScale);
                        const float imageH = imageW * (static_cast<float>(impedanceGuideH) / static_cast<float>(impedanceGuideW));
                        const float imageSpare = (avail - imageW) * 0.5f;
                        if (imageSpare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + imageSpare);
                        ImGui::Image((void*)(intptr_t)impedanceGuideTex, ImVec2(imageW, imageH));
                        ImGui::Spacing();
                    }
                    if (isCheckingImpedance) {
                        const char* chanNames[5] = { "Channel 1", "Channel 2", "Channel 3", "Channel 4", "REF" };
                        bool allUnder = true;
                        ImGui::Spacing();
                        for (int i = 0; i < 5; ++i) {
                            const bool under = currentImpedances[i] < 150.0f;
                            if (!under) allUnder = false;
                            char line[64];
                            snprintf(line, sizeof(line), "%s: %.1f k\xCE\xA9", chanNames[i], currentImpedances[i]);
                            const float width = ImGui::CalcTextSize(line).x;
                            const float avail = ImGui::GetContentRegionAvail().x;
                            const float shift = (avail - width) * 0.5f;
                            if (shift > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + shift);
                            ImGui::TextColored(under
                                ? ImVec4(0.19f, 0.44f, 0.35f, 1.0f)
                                : ImVec4(0.88f, 0.22f, 0.18f, 1.0f),
                                "%s", line);
                        }
                        ImGui::Spacing();
                        ImGui::PushStyleColor(ImGuiCol_Text, allUnder
                            ? ImVec4(0.19f, 0.44f, 0.35f, 1.0f)
                            : ImVec4(0.25f, 0.30f, 0.34f, 1.0f));
                        DrawCenteredText(allUnder
                            ? "Every channel is under 150 k\xCE\xA9."
                            : "Keep adjusting until every channel is under 150 k\xCE\xA9.");
                        ImGui::PopStyleColor();
                    }
                }
                else {
                    DrawCenteredText("Connect to the board.");
                    ImGui::Spacing();
                    {
                        const ImVec2 macSize = ImGui::CalcTextSize("MAC / Port");
                        const ImVec2 macBtn(macSize.x + ImGui::GetStyle().FramePadding.x * 2.0f, 0.0f);
                        const float spare = ImGui::GetContentRegionAvail().x - macBtn.x;
                        if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
                        if (ImGui::SmallButton("MAC / Port")) openMacPortPopup = true;
                    }
                    ImGui::Spacing();
                    if (isConnected) {
                        const ImVec2 btn(220.0f * m_dpiScale, 48.0f * m_dpiScale);
                        const float spare = ImGui::GetContentRegionAvail().x - btn.x;
                        if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
                        if (ImGui::Button("Disconnect", btn)) reqDisconnect = true;
                    }
                    else {
                        const char* findLabel = isCheckingImpedance
                            ? "Stop impedance check and connect"
                            : "Find the board";
                        const float findW = std::max(220.0f * m_dpiScale,
                            ImGui::CalcTextSize(findLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f);
                        const ImVec2 btn(findW, 48.0f * m_dpiScale);
                        const float spare = ImGui::GetContentRegionAvail().x - btn.x;
                        if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
                        if (ImGui::Button(findLabel, btn)) reqConnect = true;
                    }
                    ImGui::Spacing();
                    {
                        const char* statusText = isConnected ? "Status : Connected" : "Status : Disconnected";
                        ImGui::PushFont(nullptr, ImGui::GetFontSize() * 2.0f);
                        const float radius = 12.0f * m_dpiScale;
                        const float gap = 10.0f * m_dpiScale;
                        const float textW = ImGui::CalcTextSize(statusText).x;
                        const float rowW = radius * 2.0f + gap + textW;
                        const float spare = ImGui::GetContentRegionAvail().x - rowW;
                        if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare * 0.5f);
                        const ImVec2 origin = ImGui::GetCursorScreenPos();
                        const float lineH = ImGui::GetTextLineHeight();
                        ImGui::GetWindowDrawList()->AddCircleFilled(
                            ImVec2(origin.x + radius, origin.y + lineH * 0.5f),
                            radius,
                            isConnected ? IM_COL32(46, 160, 67, 255) : IM_COL32(160, 166, 172, 255));
                        ImGui::Dummy(ImVec2(radius * 2.0f, lineH));
                        ImGui::SameLine(0.0f, gap);
                        ImGui::TextUnformatted(statusText);
                        ImGui::PopFont();
                    }
                    if (!isConnected) {
                        ImGui::Spacing();
                        DrawCenteredText("If finding the board fails, unplug the dongle and plug it in again.");
                    }
                }

                checklistContentH[checklistStep] = ImGui::GetCursorPosY() - checklistStartY;
                ImGui::EndChild();
                ImGui::PopStyleVar(3);
                ImGui::PopStyleColor();

                if (checklistStep < 4) {
                    const ImVec2 nextSize(120.0f * m_dpiScale, nextH);
                    const float spare = ImGui::GetContentRegionAvail().x - nextSize.x;
                    if (spare > 0.0f) ImGui::SetCursorPosX(ImGui::GetCursorPosX() + spare);
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.13f, 0.14f, 0.16f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.22f, 0.23f, 0.26f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.08f, 0.09f, 0.10f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 16.0f * m_dpiScale);
                    if (ImGui::Button("Next", nextSize)) {
                        stepPassed[checklistStep] = true;
                        ++checklistStep;
                    }
                    ImGui::PopStyleVar();
                    ImGui::PopStyleColor(4);
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Impedance Check", nullptr, impedanceFlags)) {
            boardTab = 1;
            ImGui::Spacing();
            const float macBtnW = 110.0f * m_dpiScale;
            const float checkH = 40.0f;
            if (ImGui::Button("MAC / Port##imp", ImVec2(macBtnW, checkH))) openMacPortPopup = true;
            ImGui::SameLine();
            if (isCheckingImpedance) {
                if (ImGui::Button("Stop Checking", ImVec2(-1, checkH))) {
                    reqStopImpedanceCheck = true;
                }
            }
            else {
                const char* checkLabel = isConnected ? "Disconnect and Check" : "Check Impedance";
                if (ImGui::Button(checkLabel, ImVec2(-1, checkH))) {
                    reqImpedanceCheck = true;
                }
            }

            ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();

            // Calculate widths BEFORE initializing columns to keep layout boundaries stable
            float leftColumnWidth = ImGui::GetContentRegionAvail().x * 0.60f;

            // Initialize 2-Column Layout
            ImGui::Columns(2, "ImpedanceColumns", false);
            ImGui::SetColumnWidth(0, leftColumnWidth);

            // ===================================
            // COLUMN 1: 3D HEAD VIEWPORT
            // ===================================
            ImGui::BeginChild("HeadViewPanel", ImVec2(0, 0), true);

            ImVec2 viewportSize = ImGui::GetContentRegionAvail();
            headObject.Draw();

            headObject.UpdateSubObjectScreenPositions(viewportSize, ImGui::GetItemRectMin());

            struct PanelData {
                int id;
                bool isNew;
                ImVec2 startPos;
            };
            static std::vector<PanelData> openPanels;

            // NEW: Global focus restoration trigger flag
            static bool pushPanelsToFront = false;

            if (ImGui::IsMouseReleased(0) && ImGui::IsItemHovered() && !ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f)) {
                ImVec2 mousePos = ImGui::GetMousePos();
                float closestDistance = viewportSize.x * 0.05f;
                int clickedID = -1;

                for (const auto& obj : headObject.subObjects) {
                    if (!obj.isSelectable) continue;

                    float dx = mousePos.x - obj.screenPos.x;
                    float dy = mousePos.y - obj.screenPos.y;
                    float dist = sqrt(dx * dx + dy * dy);

                    if (dist < closestDistance) {
                        closestDistance = dist;
                        clickedID = obj.id;
                    }
                }

                if (clickedID != -1) {
                    headObject.selectedObjectID = clickedID;

                    bool alreadyOpen = false;
                    for (const auto& panel : openPanels) {
                        if (panel.id == clickedID) {
                            alreadyOpen = true;
                            break;
                        }
                    }

                    if (!alreadyOpen) {
                        openPanels.push_back({ clickedID, true, ImVec2(mousePos.x - 15, mousePos.y - 15) });
                    }
                }

                // Whenever a click registers in the viewport, tell all panels to pop back to the top
                pushPanelsToFront = true;
            }

            ImGui::EndChild();
            ImGui::NextColumn();

            // ===================================
            // COLUMN 2: IMPEDANCE VALUE LIST
            // ===================================
            ImGui::BeginChild("ImpedanceListPanel", ImVec2(0, 0), true);
            const float panelW = ImGui::GetContentRegionAvail().x;

            ImFont* statusFont = ImGui::GetFont();
            if (fonts.find(16) != fonts.end() && fonts[16] != nullptr) statusFont = fonts[16];

            const float lineThickness = std::max(2.0f, 2.5f * m_dpiScale);
            {
                const ImVec2 linePos = ImGui::GetCursorScreenPos();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    linePos,
                    ImVec2(linePos.x + panelW, linePos.y + lineThickness),
                    IM_COL32(74, 163, 223, 255));
                ImGui::Dummy(ImVec2(panelW, lineThickness));
            }
            ImGui::Spacing();

            const float baseFont = std::max(1.0f, ImGui::GetFontSize());
            const float padY = ImGui::GetStyle().FramePadding.y;
            const float spacingX = ImGui::GetStyle().ItemSpacing.x;
            const float spacingY = ImGui::GetStyle().ItemSpacing.y;
            const float budget = std::max(1.0f, ImGui::GetContentRegionAvail().y);
            // Title + separator gap + five rows + four row gaps, in the figure's ratio.
            const float fsCoeff = 10.45f;
            const float padCoeff = 2.0f * (0.45f + 5.0f + 4.0f);
            const float fixedH = padY * padCoeff + spacingY * 12.0f + 1.0f;
            float fontSize = (budget * 0.78f - fixedH) / fsCoeff;
            fontSize = std::max(8.0f, fontSize);

            const char* widestLabel = "Channel 4: 0000.0 k\xCE\xA9";
            for (int attempt = 0; attempt < 4; ++attempt) {
                if (statusFont) ImGui::PushFont(statusFont, fontSize);
                const float textW = ImGui::CalcTextSize(widestLabel).x;
                if (statusFont) ImGui::PopFont();
                const float dotW = 25.0f * m_dpiScale * (fontSize / baseFont);
                const float need = dotW + spacingX + textW;
                const float limit = std::max(32.0f, panelW);
                if (need <= limit || need < 1.0f) break;
                fontSize = std::max(8.0f, fontSize * limit / need);
            }

            const float glyphScale = fontSize / baseFont;
            if (statusFont) ImGui::PushFont(statusFont, fontSize);
            ImGui::TextUnformatted("Electrode Status");
            ImGui::Separator();
            const float frameH = ImGui::GetFrameHeight();
            ImGui::Dummy(ImVec2(1.0f, frameH * 0.45f));

            const char* chanNames[5] = { "Channel 1", "Channel 2", "Channel 3", "Channel 4", "REF" };
            for (int i = 0; i < 5; i++) {
                ImU32 col = IM_COL32(224, 56, 45, 255); // Default Red
                if (currentImpedances[i] <= 10)      col = IM_COL32(49, 113, 89, 255);
                else if (currentImpedances[i] <= 50) col = IM_COL32(184, 220, 105, 255);
                else if (currentImpedances[i] <= 100)col = IM_COL32(221, 178, 13, 255);
                else if (currentImpedances[i] <= 150)col = IM_COL32(253, 94, 52, 255);

                // 3. Draw circle indicator centered vertically with the text line
                const ImVec2 p = ImGui::GetCursorScreenPos();
                const float verticalCenter = frameH * 0.5f;
                ImGui::GetWindowDrawList()->AddCircleFilled(
                    ImVec2(p.x + (10.0f * m_dpiScale * glyphScale), p.y + verticalCenter),
                    8.0f * m_dpiScale * glyphScale, col);

                ImGui::Dummy(ImVec2(25.0f * m_dpiScale * glyphScale, frameH));
                ImGui::SameLine();

                ImGui::Text("%s: %.1f k\xCE\xA9", chanNames[i], currentImpedances[i]);

                if (i + 1 < 5) ImGui::Dummy(ImVec2(1.0f, frameH));
            }
            if (statusFont) ImGui::PopFont();

            const char* connectLabel = "Connect to board";
            if (isCheckingImpedance) connectLabel = "Stop checking and connect to board";
            else if (isConnected) connectLabel = "Disconnect";
            const float connectH = 40.0f * m_dpiScale;
            const float connectGap = 8.0f * m_dpiScale;
            const float remainH = ImGui::GetContentRegionAvail().y;
            if (remainH > connectH + connectGap) {
                ImGui::Dummy(ImVec2(1.0f, remainH - connectH - connectGap));
            }
            else {
                ImGui::Spacing();
            }
            if (ImGui::Button(connectLabel, ImVec2(-1.0f, connectH))) {
                if (isConnected && !isCheckingImpedance) reqDisconnect = true;
                else reqConnect = true;
            }
            ImGui::EndChild();

            // ===================================
            // FLOATING COMPONENT INFO WINDOWS
            // ===================================
            for (auto it = openPanels.begin(); it != openPanels.end(); ) {
                bool keepOpen = true;

                const SubObject* targetObj = nullptr;
                for (const auto& obj : headObject.subObjects) {
                    if (obj.id == it->id) {
                        targetObj = &obj;
                        break;
                    }
                }

                if (targetObj) {
                    ImGuiWindowFlags windowFlags = ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysVerticalScrollbar;

                    ImGuiViewport* viewport = ImGui::GetMainViewport();

                    // 1. Calculate Width (e.g., 12.5% of total screen width)
                    float responsiveWidth = viewport->WorkSize.x * 0.125f;
                    if (responsiveWidth < 220.0f) responsiveWidth = 220.0f;

                    // NEW: 2. Calculate Height (e.g., 35% of total screen height)
                    float responsiveHeight = viewport->WorkSize.y * 0.35f;
                    if (responsiveHeight < 300.0f) responsiveHeight = 300.0f;

                    // 3. Apply the limits on the very first frame
                    if (it->isNew) {
                        ImGui::SetNextWindowPos(it->startPos, ImGuiCond_Always);

                        // Set the exact initial dimensions based on our responsive math
                        ImGui::SetNextWindowSize(ImVec2(responsiveWidth, responsiveHeight), ImGuiCond_Always);

                        it->isNew = false;
                    }

                    std::string windowLabel = targetObj->name + "###CompWindow_" + std::to_string(targetObj->id);

                    ImGui::Begin(windowLabel.c_str(), &keepOpen, windowFlags);

                    if (pushPanelsToFront) {
                        ImGui::SetWindowFocus();
                    }
                    if (!ImGui::IsWindowCollapsed()) {

                        float currentWidth = ImGui::GetWindowWidth();
                        float fontScale = currentWidth / responsiveWidth;

                        if (fontScale < 1.0f) fontScale = 1.0f;
                        if (fontScale > 2.0f) fontScale = 2.0f;
                        ImGui::SetWindowFontScale(fontScale);

                        // ==================================================
                        // 1. LIVE HARDWARE CONTROL & IMPEDANCE MAPPING (FIRST)
                        // ==================================================
                        // Map the 3D model node names to their corresponding array indices
                        int chanIdx = -1;
                        if (targetObj->name == "PO7")      chanIdx = 0;
                        else if (targetObj->name == "O1") chanIdx = 1;
                        else if (targetObj->name == "O2")  chanIdx = 2;
                        else if (targetObj->name == "PO8")  chanIdx = 3;
                        else if (targetObj->name == "A2")  chanIdx = 4;

                        if (chanIdx != -1) {
                            const float imp = currentImpedances[chanIdx];
                            if (chanIdx == 4) ImGui::Text("REF: %.1f k\xCE\xA9", imp);
                            else ImGui::Text("Channel %d: %.1f k\xCE\xA9", chanIdx + 1, imp);

                            // Clear separator to divide the hardware row from the image below
                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();
                        }

                        // ==================================================
                        // 2. IMAGE RATIO PRESERVATION (SECOND)
                        // ==================================================
                        if (targetObj->textureID != 0) {
                            // 1. Get exact available horizontal width in the user's resized panel
                            float availWidth = ImGui::GetContentRegionAvail().x;
                            float aspectRatio = 0.83f;

                            // 3. Math ensures height perfectly matches the width context natively
                            ImVec2 dynamicDisplaySize = ImVec2(availWidth, availWidth * aspectRatio);

                            ImGui::Image((void*)(intptr_t)targetObj->textureID, dynamicDisplaySize);

                            // Clear separator to divide the image from the description below
                            ImGui::Spacing();
                            ImGui::Separator();
                            ImGui::Spacing();
                        }

                        // ==================================================
                        // 3. DESCRIPTION (THIRD)
                        // ==================================================
                        ImGui::TextWrapped("%s", targetObj->description.c_str());

                        ImGui::SetWindowFontScale(1.0f); // Reset
                    }

                    ImGui::End();
                }

                if (!keepOpen) {
                    if (headObject.selectedObjectID == it->id) {
                        headObject.selectedObjectID = -1;
                    }
                    it = openPanels.erase(it);
                }
                else {
                    ++it;
                }
            }

            if (pushPanelsToFront) {
                pushPanelsToFront = false;
            }

            ImGui::Columns(1);
            ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        ImGui::EndChild();
    }
    else if (sideTab == 1) {
    ImGui::BeginChild("DataPanel", ImVec2(0, 0), true, panelScrollFlags);

    DrawLessonNav(lessonStep, m_dpiScale);
    if (lessonStep == 1) {
        if (DrawLessonChoice("Lines##wavesView", "Lines", wavesView == 0, m_dpiScale)) wavesView = 0;
        ImGui::SameLine();
        if (DrawLessonChoice("Bands##wavesView", "Bands", wavesView == 1, m_dpiScale)) wavesView = 1;
    }
    else if (lessonStep == 0) {
        if (DrawLessonChoice("Calibrate##lightsView", "Calibrate", lightsView == 1, m_dpiScale)) lightsView = 1;
        ImGui::SameLine();
        if (DrawLessonChoice("Boards##lightsView", "Boards", lightsView == 0, m_dpiScale)) lightsView = 0;
    }

    if (lessonStep == 1 && wavesView == 0) {
                    signalTabActive.store(true);
                    ImGui::BeginChild("SSVEPSignalTopPanel", ImVec2(0.0f, 0.0f), true, panelScrollFlags);
                    DrawSignalEEGPanel();
                    ImGui::EndChild();
    }

                if (lessonStep == 0 && lightsView == 0) {
            ImVec2 avail = ImGui::GetContentRegionAvail();
            const float spacing = ImGui::GetStyle().ItemSpacing.y;
            const float bottomH = avail.y * 0.10f;
            const float topH = std::max(0.0f, avail.y - bottomH - spacing);

            ImGui::BeginChild("SSVEPTopPanel", ImVec2(0.0f, topH), true, ImGuiWindowFlags_HorizontalScrollbar);
            {
                const char* patternItems[] = { "Plain Board", "QR Code", "Checkerboard" };
                ImGui::SetNextItemWidth(160.0f * m_dpiScale);
                if (ImGui::Combo("Pattern", &SSVEPPatternMode, patternItems, IM_ARRAYSIZE(patternItems))) {
                    SSVEPBoardLayout.patternMode = SSVEPPatternMode;
                }
                
                if (SSVEPPatternHasContrast(SSVEPPatternMode)) {
                    ImGui::SameLine();
                    if (ImGui::Checkbox("Contrast Mode", &SSVEPContrastMode)) {
                        SSVEPBoardLayout.contrastMode = SSVEPContrastMode;
                    }
                }

                ImGui::SameLine();
                if (ImGui::Checkbox("Smooth Flicker", &SSVEPSmoothMode)) {
                    SSVEPBoardLayout.smoothMode = SSVEPSmoothMode;
                }

                ImGui::Spacing();

                ImVec2 content = ImGui::GetContentRegionAvail();
                const float toggleH = 28.0f * m_dpiScale;
                const float toggleW = 52.0f * m_dpiScale;
                const float rowPad = 8.0f * m_dpiScale;
                const float rowH = toggleH + rowPad;

                ImVec2 previewOrigin = ImGui::GetCursorScreenPos();
                ImVec2 previewSize = ImVec2(content.x, std::max(0.0f, content.y - rowH));

                float monitorW = 1920.0f;
                float monitorH = 1080.0f;
                GetContainingMonitorSize(window, &monitorW, &monitorH);

                DrawSSVEPPreviewBoards(previewOrigin, previewSize, SSVEPPreviewEnabled, m_dpiScale, SSVEPKeyFont,
                    &SSVEPBoardLayout, &SSVEPBoardLayoutInit, monitorW, monitorH, refresh, SSVEPFrame, patternTex, patternInvTex,
                    ssvepFlickerPaused.load());

                ImGui::Dummy(previewSize);

                if (hudOverlay.IsActive()) {
                    hudOverlay.Sync(SSVEPBoardLayout);
                }

                const char* hideAllLabel = "Hide All";
                const char* showAllLabel = "Show All";
                const char* previewLabel = "Preview";
                const char* resetLabel = "Reset";
                const float labelW = ImGui::CalcTextSize(previewLabel).x;

                const float gap = 8.0f * m_dpiScale;
                const ImVec2 hideAllSize(ImGui::CalcTextSize(hideAllLabel).x + 16.0f * m_dpiScale, toggleH);
                const ImVec2 showAllSize(ImGui::CalcTextSize(showAllLabel).x + 16.0f * m_dpiScale, toggleH);
                const ImVec2 resetSize(
                    ImGui::CalcTextSize(resetLabel).x + 16.0f * m_dpiScale,
                    toggleH);

                const float groupW = hideAllSize.x + gap + showAllSize.x + gap + labelW + gap + toggleW + gap + resetSize.x;
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + std::max(0.0f, (ImGui::GetContentRegionAvail().x - groupW) * 0.5f));

                if (ImGui::Button(hideAllLabel, hideAllSize)) {
                    for (int i = 0; i < kSSVEPBoardCount; ++i) {
                        SSVEPBoardLayout.visible[i] = false;
                    }
                }
                ImGui::SameLine(0.0f, gap);

                if (ImGui::Button(showAllLabel, showAllSize)) {
                    for (int i = 0; i < kSSVEPBoardCount; ++i) {
                        SSVEPBoardLayout.visible[i] = true;
                    }
                }
                ImGui::SameLine(0.0f, gap);

                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted(previewLabel);
                ImGui::SameLine(0.0f, gap);
                DrawSlideToggle("##SSVEPPreviewToggle", &SSVEPPreviewEnabled, m_dpiScale);
                ImGui::SameLine(0.0f, gap);
                if (ImGui::Button(resetLabel, resetSize)) {
                    // 1. Reset Positions (triggers recalculation in DrawSSVEPPreviewBoards)
                    SSVEPBoardLayoutInit = false; 
                    
                    // 2. Reset box sizes to the default and show every board
                    for (int i = 0; i < kSSVEPBoardCount; ++i) {
                        SSVEPBoardLayout.sizeFrac[i] = kSSVEPDefaultSizeFrac;
                        SSVEPBoardLayout.visible[i] = true;
                    }
                    
                    // 3. Reset Frequencies to defaults
                    SSVEPBoardLayout.customHz[0] = kSSVEPTargetHz[0];
                    SSVEPBoardLayout.customHz[1] = kSSVEPTargetHz[1];
                    SSVEPBoardLayout.customHz[2] = kSSVEPTargetHz[2];
                    SSVEPBoardLayout.customHz[3] = kSSVEPTargetHz[3];

                    // 4. Reset Keybinds using our new InputManager method
                    InputManager::GetInstance().ResetAllKeys();
                }
            }
            ImGui::EndChild();

            ImGui::BeginChild("SSVEPBottomPanel", ImVec2(0.0f, 0.0f), true, ImGuiWindowFlags_HorizontalScrollbar);
            {
                const float gap = ImGui::GetStyle().ItemSpacing.x;
                ImVec2 btnArea = ImGui::GetContentRegionAvail();
                const float btnW = std::max(1.0f, (btnArea.x - gap) * 0.5f);
                const float btnH = std::max(1.0f, btnArea.y);

                if (ImGui::Button("Test", ImVec2(btnW, btnH))) {
                    if (hudOverlay.IsActive()) {
                        hudOverlay.Leave();
                    }
                    EnterSSVEPTestFullscreen(window, &m_preTestX, &m_preTestY, &m_preTestW, &m_preTestH);
                    GenerateSSVEPTestSequence(SSVEPTestSeq, &SSVEPTestSeqLen, SSVEPBoardLayout.visible);
                    SSVEPTestIndex = 0;
                    SSVEPTestCorrect = 0;
                    SSVEPTestDone = false;
                    for (int i = 0; i < 12; ++i) SSVEPTestHit[i] = false;
                    SSVEPTestMode = true;
                }
                ImGui::SameLine();

                if (hudOverlay.IsActive()) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.85f, 0.12f, 0.12f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.95f, 0.22f, 0.22f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.70f, 0.08f, 0.08f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                    if (ImGui::Button("Exit HUD Mode", ImVec2(btnW, btnH))) {
                        hudOverlay.Leave();
                    }
                    ImGui::PopStyleColor(4);
                }
                else if (ImGui::Button("HUD Mode", ImVec2(btnW, btnH))) {
                    float monitorW = 1920.0f;
                    float monitorH = 1080.0f;
                    GetContainingMonitorSize(window, &monitorW, &monitorH);
                    EnsureSSVEPBoardLayout(SSVEPBoardLayout, SSVEPBoardLayoutInit, monitorW, monitorH, m_dpiScale);
                    hudOverlay.Enter(window, SSVEPBoardLayout);
                }
            }
            ImGui::EndChild();
                }

                if (lessonStep == 0 && lightsView == 1) {
                    DrawSSVEPCalibrationTab(SSVEPBoardLayout, m_dpiScale, isConnected, SSVEPCalibration, window,
                        patternTex, patternInvTex, SSVEPKeyFont, *this);
                }

        if (lessonStep == 1 && wavesView == 1) {
            signalTabActive.store(true);
            ImGui::Spacing();

            const char* waves[] = {
                "Delta (2-4Hz)",
                "Theta (4-8Hz)",
                "Alpha (8-13Hz)",
                "Beta (13-30Hz)",
                "Gamma (30-45Hz)"
            };
            for (int i = 0; i < 5; i++) {
                ImGui::Checkbox(waves[i], &selectedWaves[i]);
                if (i < 4) ImGui::SameLine();
            }
            ImGui::Spacing();

            EEGPlotSnapshot bandSnap;
            {
                std::lock_guard<std::mutex> lock(eegPlotMutex);
                bandSnap = eegPlot;
            }
            const int fs = bandSnap.samplingRate > 0 ? bandSnap.samplingRate : 200;
            const float bandLo[5] = { 1.0f, 4.0f, 8.0f, 13.0f, 30.0f };
            const float bandHi[5] = { 4.0f, 8.0f, 13.0f, 30.0f, 50.0f };
            double freq[512];
            double ampl[4][512];
            int specCount = 0;
            double yMax = 1.0;
            for (int ch = 0; ch < 4; ++ch) {
                int n = std::clamp(bandSnap.liveCount[ch], 0, kEEGLiveSpectrumCapacity);
                if (n > 512) n = 512;
                if (n % 2) --n;
                if (n < 32) continue;
                std::vector<double> row(static_cast<size_t>(n));
                const int start = bandSnap.liveCount[ch] - n;
                double mean = 0.0;
                for (int i = 0; i < n; ++i) {
                    row[static_cast<size_t>(i)] = bandSnap.liveY[ch][start + i];
                    mean += row[static_cast<size_t>(i)];
                }
                mean /= static_cast<double>(n);
                for (int i = 0; i < n; ++i) row[static_cast<size_t>(i)] -= mean;
                try {
                    int fftLen = 0;
                    std::complex<double>* fft = DataFilter::perform_fft(
                        row.data(), n, (int)WindowOperations::HANNING, &fftLen);
                    if (fft == nullptr || fftLen <= 0) {
                        delete[] fft;
                        continue;
                    }
                    const int keep = std::min(fftLen, 512);
                    if (specCount == 0) {
                        specCount = keep;
                        for (int i = 0; i < keep; ++i) {
                            freq[i] = static_cast<double>(i) * static_cast<double>(fs) / static_cast<double>(n);
                        }
                    }
                    for (int i = 0; i < keep; ++i) {
                        const double f = freq[i];
                        bool show = false;
                        for (int b = 0; b < 5; ++b) {
                            if (selectedWaves[b] && f >= bandLo[b] && f < bandHi[b]) show = true;
                        }
                        if (f < 1.0 || f > 50.0 || !show) {
                            ampl[ch][i] = std::numeric_limits<double>::quiet_NaN();
                            continue;
                        }
                        // Same single-sided amplitude as the OpenBCI GUI FFT plot.
                        double mag = std::abs(fft[i]) / static_cast<double>(n);
                        if (i != 0 && i != n / 2) mag *= 2.0;
                        if (!std::isfinite(mag) || mag < 0.1) mag = 0.1;
                        ampl[ch][i] = mag;
                        if (mag > yMax) yMax = mag;
                    }
                    delete[] fft;
                }
                catch (const BrainFlowException&) {
                }
            }
            yMax = std::max(1.0, yMax * 1.2);

            static bool fitBands = true;
            if (ImPlot::BeginPlot("##Current Band Powers", ImVec2(-1, ImGui::GetContentRegionAvail().y * 0.5f))) {
                ImPlot::SetupAxes("Frequency (Hz)", "Amplitude (\xC2\xB5V)", ImPlotAxisFlags_None, ImPlotAxisFlags_None);
                ImPlot::SetupAxisScale(ImAxis_Y1, ImPlotScale_Log10);
                if (fitBands) {
                    ImPlot::SetupAxisLimits(ImAxis_X1, 1.0, 50.0, ImPlotCond_Always);
                    ImPlot::SetupAxisLimits(ImAxis_Y1, 0.1, yMax, ImPlotCond_Always);
                    fitBands = false;
                }

                const ImVec4 cols[4] = {
                    ImVec4(0.20f, 0.62f, 0.92f, 1.0f),
                    ImVec4(0.95f, 0.55f, 0.16f, 1.0f),
                    ImVec4(0.28f, 0.74f, 0.42f, 1.0f),
                    ImVec4(0.78f, 0.38f, 0.74f, 1.0f)
                };
                for (int ch = 0; ch < 4; ++ch) {
                    if (specCount < 2) break;
                    char name[16];
                    snprintf(name, sizeof(name), "Ch %d", ch + 1);
                    ImPlotSpec spec;
                    spec.LineColor = cols[ch];
                    spec.LineWeight = 1.4f;
                    ImPlot::PlotLine(name, freq, ampl[ch], specCount, spec);
                }
                const ImVec2 plotPos = ImPlot::GetPlotPos();
                const ImVec2 plotSize = ImPlot::GetPlotSize();
                ImPlot::EndPlot();
                if (DrawZoomFitButton("##bandFit", plotPos, plotSize)) fitBands = true;
            }
        }

        if (lessonStep == 2) {
            signalTabActive.store(true);
            ImGui::BeginChild("SSVEPSignalBottomPanel", ImVec2(0.0f, 0.0f), true, panelScrollFlags);
            DrawSignalSpectrumPanel();
            ImGui::EndChild();
        }
    ImGui::EndChild();
    }
    else {
        ImGui::BeginChild("GamePanel", ImVec2(0, 0), true, panelScrollFlags);
        if (GameFont) ImGui::PushFont(GameFont);
        if (ImGui::BeginTabBar("GameTabs")) {
            const ImGuiTabItemFlags typeFlags = (selectGameTab && gameTab == 0) ? ImGuiTabItemFlags_SetSelected : 0;
            const ImGuiTabItemFlags raceFlags = (selectGameTab && gameTab == 1) ? ImGuiTabItemFlags_SetSelected : 0;
            if (selectGameTab) selectGameTab = false;
            if (ImGui::BeginTabItem("TypeRacer", nullptr, typeFlags)) {
                gameTab = 0;
                DrawTypeRacer(m_dpiScale, GameFont);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Racecar", nullptr, raceFlags)) {
                gameTab = 1;
                DrawRaceCarPicker(m_dpiScale);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
        if (GameFont) ImGui::PopFont();
        ImGui::EndChild();
    }

    static char macDraft[6][3] = {};
    static int portDraft = 0;
    if (openMacPortPopup) {
        for (int i = 0; i < 6; ++i) {
            memcpy(macDraft[i], macParts[i], 3);
        }
        portDraft = selectedPortIdx;
        ImGui::OpenPopup("##BoardMacPort");
        ImGui::SetNextWindowFocus();
        openMacPortPopup = false;
    }
    float macPopupW = 560.0f * m_dpiScale;
    if (isCheckingImpedance) {
        const float need = ImGui::CalcTextSize("Stop impedance check and connect").x * 2.0f
            + ImGui::GetStyle().ItemSpacing.x
            + ImGui::GetStyle().WindowPadding.x * 2.0f
            + ImGui::GetStyle().FramePadding.x * 4.0f
            + 24.0f * m_dpiScale;
        macPopupW = std::max(macPopupW, need);
    }
    ImGui::SetNextWindowSize(ImVec2(macPopupW, 0.0f), ImGuiCond_Always);
    if (ImGui::BeginPopupModal("##BoardMacPort", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const ImVec2 winPos = ImGui::GetWindowPos();
        const ImVec2 winSize = ImGui::GetWindowSize();
        const float titleH = ImGui::GetFrameHeight();
        const ImVec2 closeMin(winPos.x + winSize.x - titleH, winPos.y);
        const ImVec2 closeMax(winPos.x + winSize.x, winPos.y + titleH);
        const bool closeHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)
            && ImGui::IsMouseHoveringRect(closeMin, closeMax, false);
        if (closeHovered) ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (closeHovered && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            ImGui::CloseCurrentPopup();
        }
        {
            const float inset = titleH * 0.32f;
            const ImU32 cross = closeHovered
                ? IM_COL32(230, 45, 45, 255)
                : IM_COL32(200, 28, 28, 255);
            const float thick = std::max(2.0f, 2.2f * m_dpiScale);
            ImDrawList* draw = ImGui::GetWindowDrawList();
            draw->PushClipRect(closeMin, closeMax, false);
            draw->AddLine(ImVec2(closeMin.x + inset, closeMin.y + inset), ImVec2(closeMax.x - inset, closeMax.y - inset), cross, thick);
            draw->AddLine(ImVec2(closeMax.x - inset, closeMin.y + inset), ImVec2(closeMin.x + inset, closeMax.y - inset), cross, thick);
            draw->PopClipRect();
        }
        DrawMacPortFields(*this, m_dpiScale, "popup", macDraft, portDraft, 0.0f);
        ImGui::Spacing();
        auto commitMacDraft = [&]() {
            for (int i = 0; i < 6; ++i) memcpy(macParts[i], macDraft[i], 3);
            selectedPortIdx = portDraft;
            snprintf(macAddress, sizeof(macAddress), "%s:%s:%s:%s:%s:%s",
                macParts[0], macParts[1], macParts[2], macParts[3], macParts[4], macParts[5]);
        };
        const float actionGap = ImGui::GetStyle().ItemSpacing.x;
        const float actionW = std::max(1.0f, (ImGui::GetContentRegionAvail().x - actionGap) * 0.5f);
        const float actionH = 36.0f * m_dpiScale;
        if (ImGui::Button("Check Impedance", ImVec2(actionW, actionH))) {
            commitMacDraft();
            sideTab = 0;
            boardTab = 1;
            selectBoardTab = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        const char* popupConnect = "Connect";
        if (isCheckingImpedance) popupConnect = "Stop impedance check and connect";
        else if (isConnected) popupConnect = "Disconnect";
        if (ImGui::Button(popupConnect, ImVec2(actionW, actionH))) {
            if (isCheckingImpedance) {
                commitMacDraft();
                reqConnect = true;
            }
            else if (isConnected) {
                reqDisconnect = true;
            }
            else {
                commitMacDraft();
                reqConnect = true;
            }
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    // 1. Check if main.cpp told us to show the popup
    if (showPortErrorPopup) {
        ImGui::OpenPopup("Connection Error");
        showPortErrorPopup = false; // Reset the trigger
    }

    // 2. Render the Modal Box (Locks the background until user clicks OK)
    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal("Connection Error", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {

        // Warning Icon and text
        ImGui::TextUnformatted("Unplug the dongle and plug it in again.");
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextWrapped("%s", portErrorMessage.c_str());
        ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();

        // Centered OK Button
        ImGui::SetCursorPosX((ImGui::GetWindowSize().x - 120) * 0.5f);
        if (ImGui::Button("OK", ImVec2(120, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (showRecordErrorPopup) {
        ImGui::OpenPopup("Record Error");
        showRecordErrorPopup = false;
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Record Error", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImVec4(1.0f, 0.2f, 0.2f, 1.0f), "Could not start recording");
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextUnformatted(recordErrorMessage.c_str());
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::SetCursorPosX((ImGui::GetWindowSize().x - 120) * 0.5f);
        if (ImGui::Button("OK", ImVec2(120, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (showCalibSaveError) {
        ImGui::OpenPopup("Calibration Save Error");
        showCalibSaveError = false;
    }
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (ImGui::BeginPopupModal("Calibration Save Error", NULL, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(ImVec4(1.0f, 0.2f, 0.2f, 1.0f), "Could not save calibration");
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextUnformatted(calibSaveError.c_str());
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::SetCursorPosX((ImGui::GetWindowSize().x - 120) * 0.5f);
        if (ImGui::Button("OK", ImVec2(120, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    DrawNavMenu();
    ImGui::End();

    DropCalibrationIfFrequencyChanged();
    DrawCalibrationSavePopup();
    DrawRecordConfigPopup();
}

ImVec4 UIManager::ColorConvertU32ToFloat4(ImU32 in) {
    float s = 1.0f / 255.0f;
    return ImVec4(
        ((in >> IM_COL32_R_SHIFT) & 0xFF) * s,
        ((in >> IM_COL32_G_SHIFT) & 0xFF) * s,
        ((in >> IM_COL32_B_SHIFT) & 0xFF) * s,
        ((in >> IM_COL32_A_SHIFT) & 0xFF) * s);
}

void UIManager::Cleanup() {
    SSVEPCalibration.Shutdown();
    hudOverlay.Leave();
    if (window) {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplGlfw_Shutdown();
        ImGui::DestroyContext();
        glfwDestroyWindow(window);
        glfwTerminate();
        window = nullptr;
    }
}
