#include "ThreadedSender.h"

#include <dshow.h>
#include <windows.h>
#include <cerrno>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>
#include <NIIMAQdx.h>

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "quartz.lib")
#pragma comment(lib, "Comdlg32.lib")

// UI Control IDs
#define ID_COMBO_CAMERA     101
#define ID_BTN_START        102
#define ID_BTN_STOP         103
#define ID_EDIT_IP          104
#define ID_EDIT_PORT        105
#define ID_EDIT_EXPOSURE    106
#define ID_EDIT_GAIN        107
#define ID_BTN_SET          108
#define ID_PREVIEW          109
#define ID_BTN_SEND         110
#define ID_CHK_COMPRESS     111
#define ID_PREVIEW_CANVAS   112
#define ID_BTN_SAVE_IMAGE   113
#define ID_BTN_RECORD_VIDEO 114
#define ID_CHK_AUTO_EXP     115
#define ID_CHK_OVERLAY      116

HWND hComboCam, hBtnStart, hBtnStop, hEditIP, hEditPort, hEditExp, hEditGain, hBtnSet, hBtnSend, hChkCompress, hPreviewCanvas;
HWND hBtnSaveImg, hBtnRecord, hChkAutoExp, hChkOverlay;
ThreadedSender* g_Sender = nullptr;
bool g_isRunning = false;

struct CameraOption {
    ThreadedSender::SourceType type;
    std::string displayName;
    std::string deviceId;
};

std::vector<CameraOption> g_cameraOptions;

static std::string WideToUtf8(const wchar_t* wstr) {
    if (!wstr) {
        return std::string();
    }
    int sizeNeeded = WideCharToMultiByte(CP_UTF8, 0, wstr, -1, nullptr, 0, nullptr, nullptr);
    if (sizeNeeded <= 1) {
        return std::string();
    }
    std::string out(static_cast<size_t>(sizeNeeded), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wstr, -1, &out[0], sizeNeeded, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') {
        out.pop_back();
    }
    return out;
}

static bool TryParsePort(const char* text, int& outPort) {
    if (!text || !*text) {
        return false;
    }

    char* endPtr = nullptr;
    errno = 0;
    const long parsed = strtol(text, &endPtr, 10);
    if (errno != 0 || endPtr == text || (endPtr && *endPtr != '\0')) {
        return false;
    }
    if (parsed <= 0 || parsed > 65535) {
        return false;
    }

    outPort = static_cast<int>(parsed);
    return true;
}

void AddCameraOption(HWND hCombo, ThreadedSender::SourceType type, const std::string& display, const std::string& deviceId) {
    CameraOption opt{ type, display, deviceId };
    g_cameraOptions.push_back(opt);
    const int vecIdx = static_cast<int>(g_cameraOptions.size() - 1);
    int comboIdx = static_cast<int>(SendMessageA(hCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(display.c_str())));
    if (comboIdx >= 0) {
        SendMessageA(hCombo, CB_SETITEMDATA, comboIdx, vecIdx);
    }
}

void EnumerateNICameras(HWND hCombo) {
    IMAQdxCameraInformation* pCameraInfo = nullptr;
    uInt32 count = 0;
    IMAQdxEnumerateCameras(nullptr, &count, TRUE);
    if (count == 0) {
        return;
    }

    pCameraInfo = new IMAQdxCameraInformation[count];
    IMAQdxEnumerateCameras(pCameraInfo, &count, TRUE);
    for (uInt32 i = 0; i < count; i++) {
        std::string name = pCameraInfo[i].InterfaceName;
        AddCameraOption(hCombo, ThreadedSender::SourceType::NI, "[NI] " + name, name);
    }
    delete[] pCameraInfo;
}

void EnumerateDirectShowCameras(HWND hCombo) {
    ICreateDevEnum* pDevEnum = nullptr;
    IEnumMoniker* pEnum = nullptr;

    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_ICreateDevEnum, reinterpret_cast<void**>(&pDevEnum));
    if (FAILED(hr) || !pDevEnum) {
        return;
    }

    hr = pDevEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &pEnum, 0);
    if (hr != S_OK || !pEnum) {
        pDevEnum->Release();
        return;
    }

    IMoniker* pMoniker = nullptr;
    while (pEnum->Next(1, &pMoniker, nullptr) == S_OK) {
        IPropertyBag* pPropBag = nullptr;
        std::string friendly = "DirectShow Camera";
        std::string monikerStr;

        if (SUCCEEDED(pMoniker->BindToStorage(0, 0, IID_IPropertyBag, reinterpret_cast<void**>(&pPropBag))) && pPropBag) {
            VARIANT var;
            VariantInit(&var);
            if (SUCCEEDED(pPropBag->Read(L"FriendlyName", &var, 0)) && var.vt == VT_BSTR && var.bstrVal) {
                friendly = WideToUtf8(var.bstrVal);
            }
            VariantClear(&var);
            pPropBag->Release();
        }

        IBindCtx* bindCtx = nullptr;
        LPOLESTR oleDisplayName = nullptr;
        if (SUCCEEDED(CreateBindCtx(0, &bindCtx))) {
            if (SUCCEEDED(pMoniker->GetDisplayName(bindCtx, nullptr, &oleDisplayName)) && oleDisplayName) {
                monikerStr = WideToUtf8(oleDisplayName);
                CoTaskMemFree(oleDisplayName);
            }
            bindCtx->Release();
        }

        if (!monikerStr.empty()) {
            AddCameraOption(hCombo, ThreadedSender::SourceType::DShow, "[DS] " + friendly, monikerStr);
        }

        pMoniker->Release();
    }

    pEnum->Release();
    pDevEnum->Release();
}

void EnumCameras(HWND hCombo) {
    SendMessageA(hCombo, CB_RESETCONTENT, 0, 0);
    g_cameraOptions.clear();

    EnumerateNICameras(hCombo);
    EnumerateDirectShowCameras(hCombo);
    AddCameraOption(hCombo, ThreadedSender::SourceType::Simulator, "[SIM] SIMULATOR", "SIMULATOR");

    if (!g_cameraOptions.empty()) {
        SendMessageA(hCombo, CB_SETCURSEL, 0, 0);
    }
}

void UpdateSourceControlState() {
    if (g_isRunning) {
        return;
    }

    bool niSelected = false;
    const int sel = static_cast<int>(SendMessageA(hComboCam, CB_GETCURSEL, 0, 0));
    if (sel >= 0) {
        const int idx = static_cast<int>(SendMessageA(hComboCam, CB_GETITEMDATA, sel, 0));
        if (idx >= 0 && idx < static_cast<int>(g_cameraOptions.size())) {
            niSelected = (g_cameraOptions[idx].type == ThreadedSender::SourceType::NI);
        }
    }

    bool autoExp = (SendMessageA(hChkAutoExp, BM_GETCHECK, 0, 0) == BST_CHECKED);
    EnableWindow(hEditExp, (niSelected && !autoExp) ? TRUE : FALSE);
    EnableWindow(hEditGain, niSelected ? TRUE : FALSE);
    EnableWindow(hBtnSet, niSelected ? TRUE : FALSE);
    EnableWindow(hChkAutoExp, niSelected ? TRUE : FALSE);
}

const CameraOption* GetSelectedCameraOption() {
    const int sel = static_cast<int>(SendMessageA(hComboCam, CB_GETCURSEL, 0, 0));
    if (sel < 0) {
        return nullptr;
    }
    const int idx = static_cast<int>(SendMessageA(hComboCam, CB_GETITEMDATA, sel, 0));
    if (idx < 0 || idx >= static_cast<int>(g_cameraOptions.size())) {
        return nullptr;
    }
    return &g_cameraOptions[idx];
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            CreateWindowA("STATIC", "Camera:", WS_VISIBLE | WS_CHILD, 10, 10, 60, 20, hwnd, NULL, NULL, NULL);
            hComboCam = CreateWindowA("COMBOBOX", "", WS_VISIBLE | WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL, 80, 10, 240, 120, hwnd, (HMENU)ID_COMBO_CAMERA, NULL, NULL);

            CreateWindowA("STATIC", "Target IP:", WS_VISIBLE | WS_CHILD, 10, 40, 60, 20, hwnd, NULL, NULL, NULL);
            hEditIP = CreateWindowA("EDIT", "192.168.1.100", WS_VISIBLE | WS_CHILD | WS_BORDER, 80, 40, 140, 20, hwnd, (HMENU)ID_EDIT_IP, NULL, NULL);

            CreateWindowA("STATIC", "Port:", WS_VISIBLE | WS_CHILD, 230, 40, 40, 20, hwnd, NULL, NULL, NULL);
            hEditPort = CreateWindowA("EDIT", "9000", WS_VISIBLE | WS_CHILD | WS_BORDER, 270, 40, 60, 20, hwnd, (HMENU)ID_EDIT_PORT, NULL, NULL);

            hBtnStart = CreateWindowA("BUTTON", "Start", WS_VISIBLE | WS_CHILD, 340, 10, 60, 20, hwnd, (HMENU)ID_BTN_START, NULL, NULL);
            hBtnStop = CreateWindowA("BUTTON", "Stop", WS_VISIBLE | WS_CHILD | WS_DISABLED, 410, 10, 60, 20, hwnd, (HMENU)ID_BTN_STOP, NULL, NULL);
            hBtnSend = CreateWindowA("BUTTON", "Send Stream", WS_VISIBLE | WS_CHILD | WS_DISABLED, 480, 10, 100, 20, hwnd, (HMENU)ID_BTN_SEND, NULL, NULL);
            hChkCompress = CreateWindowA("BUTTON", "Compressed (RLE)", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX, 590, 10, 140, 20, hwnd, (HMENU)ID_CHK_COMPRESS, NULL, NULL);

            CreateWindowA("STATIC", "Exposure:", WS_VISIBLE | WS_CHILD, 10, 70, 70, 20, hwnd, NULL, NULL, NULL);
            hEditExp = CreateWindowA("EDIT", "1000", WS_VISIBLE | WS_CHILD | WS_BORDER, 80, 70, 60, 20, hwnd, (HMENU)ID_EDIT_EXPOSURE, NULL, NULL);

            CreateWindowA("STATIC", "Gain:", WS_VISIBLE | WS_CHILD, 160, 70, 40, 20, hwnd, NULL, NULL, NULL);
            hEditGain = CreateWindowA("EDIT", "0", WS_VISIBLE | WS_CHILD | WS_BORDER, 200, 70, 50, 20, hwnd, (HMENU)ID_EDIT_GAIN, NULL, NULL);

            hBtnSet = CreateWindowA("BUTTON", "Apply Settings", WS_VISIBLE | WS_CHILD, 270, 70, 120, 20, hwnd, (HMENU)ID_BTN_SET, NULL, NULL);

            hChkAutoExp = CreateWindowA("BUTTON", "Auto Exposure", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX, 400, 40, 120, 20, hwnd, (HMENU)ID_CHK_AUTO_EXP, NULL, NULL);
            hChkOverlay = CreateWindowA("BUTTON", "Show Overlay", WS_VISIBLE | WS_CHILD | BS_AUTOCHECKBOX, 610, 70, 120, 20, hwnd, (HMENU)ID_CHK_OVERLAY, NULL, NULL);
            SendMessageA(hChkOverlay, BM_SETCHECK, BST_CHECKED, 0);

            hBtnSaveImg = CreateWindowA("BUTTON", "Save Image", WS_VISIBLE | WS_CHILD | WS_DISABLED, 400, 70, 100, 20, hwnd, (HMENU)ID_BTN_SAVE_IMAGE, NULL, NULL);
            hBtnRecord = CreateWindowA("BUTTON", "Record Video", WS_VISIBLE | WS_CHILD | WS_DISABLED, 510, 70, 100, 20, hwnd, (HMENU)ID_BTN_RECORD_VIDEO, NULL, NULL);

            hPreviewCanvas = CreateWindowA("STATIC", "", WS_VISIBLE | WS_CHILD | SS_BLACKRECT, 10, 100, 760, 480, hwnd, (HMENU)ID_PREVIEW_CANVAS, NULL, NULL);

            EnumCameras(hComboCam);

            g_Sender = new ThreadedSender("", "", 0);
            g_Sender->SetPreviewHWND(hPreviewCanvas);
            UpdateSourceControlState();
            break;
        }
        case WM_SIZE: {
            int width = LOWORD(lParam);
            int height = HIWORD(lParam);
            if (hPreviewCanvas) {
                int canvasHeight = height - 110;
                if (canvasHeight < 0) canvasHeight = 0;
                MoveWindow(hPreviewCanvas, 10, 100, width - 20, canvasHeight, TRUE);
            }
            break;
        }
        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            int wmEvent = HIWORD(wParam);

            if (wmId == ID_COMBO_CAMERA && wmEvent == CBN_SELCHANGE) {
                UpdateSourceControlState();
                break;
            }

            if (wmId == ID_BTN_START) {
                char ipStr[256] = {};
                GetWindowTextA(hEditIP, ipStr, 256);
                char portStr[256] = {};
                GetWindowTextA(hEditPort, portStr, 256);
                int parsedPort = 0;

                if (!TryParsePort(portStr, parsedPort)) {
                    MessageBoxA(hwnd, "Enter a valid UDP port between 1 and 65535.", "Invalid Port", MB_ICONWARNING);
                    break;
                }

                const CameraOption* selected = GetSelectedCameraOption();
                if (!selected) {
                    MessageBoxA(hwnd, "Select a camera source first.", "Source", MB_ICONWARNING);
                    break;
                }

                const CameraOption& src = *selected;
                g_Sender->SetSource(src.type, src.deviceId);
                g_Sender->SetTarget(ipStr, parsedPort);
                const bool compressEnabled = (SendMessageA(hChkCompress, BM_GETCHECK, 0, 0) == BST_CHECKED);
                g_Sender->SetCompressionEnabled(compressEnabled);

                if (g_Sender->Start()) {
                    g_isRunning = true;
                    EnableWindow(hBtnStart, FALSE);
                    EnableWindow(hBtnStop, TRUE);
                    EnableWindow(hBtnSend, TRUE);
                    EnableWindow(hBtnSaveImg, TRUE);
                    EnableWindow(hBtnRecord, TRUE);
                    EnableWindow(hComboCam, FALSE);
                    EnableWindow(hEditIP, FALSE);
                    EnableWindow(hEditPort, FALSE);

                    if (src.type == ThreadedSender::SourceType::NI) {
                        double exp = 0.0, gain = 0.0;
                        if (g_Sender->GetExposure(exp)) {
                            SetWindowTextA(hEditExp, std::to_string(exp).c_str());
                        }
                        if (g_Sender->GetGain(gain)) {
                            SetWindowTextA(hEditGain, std::to_string(gain).c_str());
                        }
                        ThreadedSender::ExposureAutoMode autoMode;
                        if (g_Sender->GetExposureAuto(autoMode)) {
                            SendMessageA(hChkAutoExp, BM_SETCHECK, (autoMode == ThreadedSender::ExposureAutoMode::Continuous) ? BST_CHECKED : BST_UNCHECKED, 0);
                        }
                    } else {
                        SetWindowTextA(hEditExp, "N/A");
                        SetWindowTextA(hEditGain, "N/A");
                    }
                    UpdateSourceControlState();
                } else {
                    int errCode = g_Sender->GetLastErrorCode();
                    char errMsg[512] = "Failed to start camera.";
                    if (errCode != 0) {
                        char szError[256] = {};
                        IMAQdxGetErrorString(static_cast<IMAQdxError>(errCode), szError, 256);
                        sprintf_s(errMsg, sizeof(errMsg), "Failed to start source.\nError Code: %d\n%s", errCode, szError);
                    }
                    MessageBoxA(hwnd, errMsg, "Source Error", MB_ICONERROR);
                }
            } else if (wmId == ID_BTN_STOP) {
                g_Sender->SetSending(false);
                SetWindowTextA(hBtnSend, "Send Stream");
                g_Sender->Stop();
                g_isRunning = false;
                EnableWindow(hBtnStart, TRUE);
                EnableWindow(hBtnStop, FALSE);
                EnableWindow(hBtnSend, FALSE);
                EnableWindow(hBtnSaveImg, FALSE);
                EnableWindow(hBtnRecord, FALSE);
                SetWindowTextA(hBtnRecord, "Record Video");
                EnableWindow(hComboCam, TRUE);
                EnableWindow(hEditIP, TRUE);
                EnableWindow(hEditPort, TRUE);
                UpdateSourceControlState();
            } else if (wmId == ID_BTN_SEND) {
                if (g_Sender) {
                    bool isSending = g_Sender->IsSending();
                    g_Sender->SetSending(!isSending);
                    SetWindowTextA(hBtnSend, !isSending ? "Stop Sending" : "Send Stream");
                }
            } else if (wmId == ID_CHK_COMPRESS) {
                if (g_Sender) {
                    const bool compressEnabled = (SendMessageA(hChkCompress, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    g_Sender->SetCompressionEnabled(compressEnabled);
                }
            } else if (wmId == ID_CHK_AUTO_EXP) {
                UpdateSourceControlState();
                if (g_Sender && g_isRunning) {
                    const bool autoExp = (SendMessageA(hChkAutoExp, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    g_Sender->SetExposureAuto(autoExp ? ThreadedSender::ExposureAutoMode::Continuous : ThreadedSender::ExposureAutoMode::Off);
                }
            } else if (wmId == ID_CHK_OVERLAY) {
                if (g_Sender) {
                    const bool overlayEnabled = (SendMessageA(hChkOverlay, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    g_Sender->SetOverlayPreviewEnabled(overlayEnabled);
                    InvalidateRect(hPreviewCanvas, NULL, TRUE);
                }
            } else if (wmId == ID_BTN_SET) {
                const CameraOption* selected = GetSelectedCameraOption();
                if (!g_Sender || !selected || selected->type != ThreadedSender::SourceType::NI) {
                    MessageBoxA(hwnd, "Exposure/Gain controls are available only for NI camera sources.", "Info", MB_ICONINFORMATION);
                    break;
                }

                char expStr[256] = {};
                GetWindowTextA(hEditExp, expStr, 256);
                char gainStr[256] = {};
                GetWindowTextA(hEditGain, gainStr, 256);

                try {
                    double exp = std::stod(expStr);
                    double gain = std::stod(gainStr);
                    
                    const bool autoExp = (SendMessageA(hChkAutoExp, BM_GETCHECK, 0, 0) == BST_CHECKED);
                    if (autoExp) {
                        g_Sender->SetExposureAuto(ThreadedSender::ExposureAutoMode::Continuous);
                    } else {
                        g_Sender->SetExposureAuto(ThreadedSender::ExposureAutoMode::Off);
                        g_Sender->SetExposure(exp);
                    }
                    g_Sender->SetGain(gain);
                    SetWindowTextA(hBtnSet, "Apply Settings");
                } catch (...) {
                    MessageBoxA(hwnd, "Invalid exposure/gain value.", "Input", MB_ICONWARNING);
                }
            } else if (wmId == ID_BTN_SAVE_IMAGE) {
                char szFileName[MAX_PATH] = "snapshot.bmp";
                OPENFILENAMEA ofn;
                ZeroMemory(&ofn, sizeof(ofn));
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hwnd;
                ofn.lpstrFilter = "Bitmap Files (*.bmp)\0*.bmp\0All Files (*.*)\0*.*\0";
                ofn.lpstrFile = szFileName;
                ofn.nMaxFile = MAX_PATH;
                ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT;
                ofn.lpstrDefExt = "bmp";

                if (GetSaveFileNameA(&ofn)) {
                    if (g_Sender) g_Sender->RequestSnapshot(szFileName);
                }
            } else if (wmId == ID_BTN_RECORD_VIDEO) {
                if (g_Sender) {
                    if (g_Sender->IsRecording()) {
                        g_Sender->StopRecording();
                        SetWindowTextA(hBtnRecord, "Record Video");
                    } else {
                        char szFileName[MAX_PATH] = "video.avi";
                        OPENFILENAMEA ofn;
                        ZeroMemory(&ofn, sizeof(ofn));
                        ofn.lStructSize = sizeof(ofn);
                        ofn.hwndOwner = hwnd;
                        ofn.lpstrFilter = "AVI Files (*.avi)\0*.avi\0All Files (*.*)\0*.*\0";
                        ofn.lpstrFile = szFileName;
                        ofn.nMaxFile = MAX_PATH;
                        ofn.Flags = OFN_EXPLORER | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_OVERWRITEPROMPT;
                        ofn.lpstrDefExt = "avi";

                        if (GetSaveFileNameA(&ofn)) {
                            g_Sender->StartRecording(szFileName);
                            SetWindowTextA(hBtnRecord, "Stop Rec");
                        }
                    }
                }
            }
            break;
        }
        case WM_DESTROY: {
            if (g_Sender) {
                g_Sender->Stop();
                delete g_Sender;
                g_Sender = nullptr;
            }
            PostQuitMessage(0);
            break;
        }
        default:
            return DefWindowProcA(hwnd, msg, wParam, lParam);
    }
    return 0;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nCmdShow) {
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const bool coInitialized = SUCCEEDED(hr);

    WNDCLASSA wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = "XPSenderGUI";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);

    RegisterClassA(&wc);

    HWND hwnd = CreateWindowA("XPSenderGUI", "XP Sender GUI", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 860, 700, NULL, NULL, hInstance, NULL);

    EnumChildWindows(hwnd, [](HWND child, LPARAM) -> BOOL {
        SendMessage(child, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
        return TRUE;
    }, 0);

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }

    if (coInitialized) {
        CoUninitialize();
    }

    return (int)msg.wParam;
}
