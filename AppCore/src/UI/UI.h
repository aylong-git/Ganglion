#pragma once
#include <map>
#include <atomic>
#include <string>
#include <vector>
#include <array>
#include <mutex>
#include <cstdint>
#include <GLFW/glfw3.h>
#include "HeadObject.h"
#include "HudOverlay.h"
#include "GanglionHandler.h"
#include "SSVEPClassifier.h"
#include "Calibration.h"

struct ImFont;

class UIManager {
public:
    UIManager();
    ~UIManager();

    HeadObject headObject;
    HudOverlay hudOverlay;
    bool Initialize();
    void Run(std::atomic<bool>& isRunning);
    void Cleanup();
    ImVec4 ColorConvertU32ToFloat4(ImU32 in);

    // Checklist panel
    char macParts[6][3] = { "", "", "", "", "", "" };
    char macAddress[18] = "";
    unsigned int macHelpTextureID = 0;
    unsigned int donglePhotoTex = 0;
    int donglePhotoW = 0;
    int donglePhotoH = 0;
    unsigned int bleSwitchTex = 0;
    int bleSwitchW = 0;
    int bleSwitchH = 0;
    unsigned int bleBlinkTex = 0;
    int bleBlinkW = 0;
    int bleBlinkH = 0;
    unsigned int impedanceGuideTex = 0;
    int impedanceGuideW = 0;
    int impedanceGuideH = 0;
    unsigned int waveChannelTex[4] = {};
    int waveChannelW[4] = {};
    int waveChannelH[4] = {};
    unsigned int menuIconTex = 0;

    unsigned int qrCodeTextureID = 0;
    unsigned int qrCodeInvTextureID = 0;
    unsigned int checkerboardTextureID = 0;
    unsigned int checkerboardInvTextureID = 0;
    int SSVEPPatternMode = 1;
    bool SSVEPContrastMode = true;
    bool SSVEPSmoothMode = true;
    int selectedPortIdx = 0;
    std::vector<std::string> availablePorts;
    bool isConnected = false;
    void UpdateAvailablePorts();

    bool showPortErrorPopup = false;
    std::string portErrorMessage = "";

    // Asynchronous flags
    bool reqConnect = false;
    bool reqDisconnect = false;

    // Control Settings
    float statusRefreshTime = 0.1f;

    // Band Power Arrays
    bool selectedWaves[5] = { true, true, true, true, true };
    float currentBandPowers[5] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };

    // Live EEG traces (filled by the worker thread)
    std::mutex eegPlotMutex;
    EEGPlotSnapshot eegPlot;
    SSVEPDetectSnapshot SSVEPDetect;
    std::atomic<bool> signalTabActive{ false };
    std::atomic<bool> ssvepFlickerPaused{ false };
    bool ssvepDetectionEnabled = true;
    std::atomic<int> monitorRefreshHz{ 60 };
    std::uint64_t SSVEPFrame = 0;

    // EEG CSV recording
    std::atomic<bool> isRecording{ false };
    bool reqStartRecord = false;
    bool reqStopRecord = false;
    bool showRecordPanel = false;
    bool showRecordErrorPopup = false;
    std::string recordErrorMessage;
    char recordFileName[256] = "";
    char recordDirectory[512] = "";
    bool showCalibSavePanel = false;
    bool calibSaveAll = false;
    bool calibSaveSelection = false;
    bool calibSaveMask[kSSVEPBoardCount] = {};
    int calibSaveBoard = -1;
    char calibSaveFileName[256] = "";
    bool showCalibSaveError = false;
    std::string calibSaveError;
    std::atomic<bool> isFolderDialogWaiting{ false };
    std::string GetFullRecordPath() const;
    void OpenCalibrationSave(int board);
    void OpenCalibrationSaveMask(const bool mask[kSSVEPBoardCount]);

    // Impedance Tab
    bool isCheckingImpedance = false;
    std::array<float, 5> currentImpedances = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
    bool reqImpedanceCheck = false;
    bool reqStopImpedanceCheck = false;
    float m_dpiScale = 1.0f;
    int m_swapInterval = 1;
    float SSVEPWindowDuration = 5.0f;
    bool SSVEPPreviewEnabled = false;
    bool SSVEPCalibTestOpen = false;
    bool SSVEPTestMode = false;
    // 0 Flickering Boards, 1 EEG Signals, 2 SSVEP Detection.
    int lessonStep = 0;
    // 0 Board, 1 SSVEP, 2 Game.
    int sideTab = 0;
    // 0 Checklist, 1 Impedance Check.
    int boardTab = 0;
    bool selectBoardTab = true;
    int checklistStep = 0;
    // 0 TypeRacer, 1 Racecar.
    int gameTab = 0;
    bool selectGameTab = false;
    bool boardSwitchReady = false;
    int wavesView = 0;
    int lightsView = 0;
    float navMenuX = 0.0f;
    float navMenuY = 0.0f;
    int SSVEPTestSeq[12] = {};
    int SSVEPTestSeqLen = 0;
    int SSVEPTestIndex = 0;
    int SSVEPTestCorrect = 0;
    bool SSVEPTestDone = false;
    bool SSVEPTestHit[12] = {};
    ImFont* SSVEPKeyFont = nullptr;
    ImFont* GameFont = nullptr;
    SSVEPBoardLayout SSVEPBoardLayout;
    bool SSVEPBoardLayoutInit = false;
    CalibrationSession SSVEPCalibration;

private:
    GLFWwindow* window;
    std::map<int, ImFont*> fonts;
    int m_preTestX = 0;
    int m_preTestY = 0;
    int m_preTestW = 1280;
    int m_preTestH = 720;
    bool m_wasIconified = false;
    bool m_recenterRecordPanel = false;

    void SetupCustomTheme();
    void RenderUI();
    void DrawSignalEEGPanel();
    void DrawSignalSpectrumPanel();
    void DrawNavMenu();
    void DrawRecordConfigPopup();
    void DrawCalibrationSavePopup();
    void FillDefaultRecordName();
    void FillCalibrationSaveName();
    void DropCalibrationIfFrequencyChanged();
    bool m_recenterCalibSavePanel = false;
    bool m_calibHzInit = false;
    float m_calibHzSeen[kSSVEPFlickerBoardCount] = {};
};
