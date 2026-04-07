#include "ThreadedSender.h"
#include <windows.h>
#include <iostream>
#include <string>
#include <vector>
#include <NIIMAQdx.h>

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

HWND hComboCam, hBtnStart, hBtnStop, hEditIP, hEditPort, hEditExp, hEditGain, hBtnSet, hBtnSend;
ThreadedSender* g_Sender = nullptr;

void EnumCameras(HWND hCombo) {
    IMAQdxCameraInformation* pCameraInfo = nullptr;
    uInt32 count = 0;
    IMAQdxEnumerateCameras(nullptr, &count, TRUE);
    if (count > 0) {
        pCameraInfo = new IMAQdxCameraInformation[count];
        IMAQdxEnumerateCameras(pCameraInfo, &count, TRUE);
        for (uInt32 i = 0; i < count; i++) {
            SendMessageA(hCombo, CB_ADDSTRING, 0, (LPARAM)pCameraInfo[i].InterfaceName);
        }
        delete[] pCameraInfo;
    }
    SendMessageA(hCombo, CB_ADDSTRING, 0, (LPARAM)"SIMULATOR");
    SendMessageA(hCombo, CB_SETCURSEL, 0, 0);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            CreateWindowA("STATIC", "Camera:", WS_VISIBLE | WS_CHILD, 10, 10, 60, 20, hwnd, NULL, NULL, NULL);
            hComboCam = CreateWindowA("COMBOBOX", "", WS_VISIBLE | WS_CHILD | CBS_DROPDOWNLIST | WS_VSCROLL, 80, 10, 120, 100, hwnd, (HMENU)ID_COMBO_CAMERA, NULL, NULL);
            
            CreateWindowA("STATIC", "Target IP:", WS_VISIBLE | WS_CHILD, 10, 40, 60, 20, hwnd, NULL, NULL, NULL);
            hEditIP = CreateWindowA("EDIT", "192.168.1.100", WS_VISIBLE | WS_CHILD | WS_BORDER, 80, 40, 120, 20, hwnd, (HMENU)ID_EDIT_IP, NULL, NULL);
            
            CreateWindowA("STATIC", "Port:", WS_VISIBLE | WS_CHILD, 210, 40, 40, 20, hwnd, NULL, NULL, NULL);
            hEditPort = CreateWindowA("EDIT", "9000", WS_VISIBLE | WS_CHILD | WS_BORDER, 250, 40, 60, 20, hwnd, (HMENU)ID_EDIT_PORT, NULL, NULL);
            
            hBtnStart = CreateWindowA("BUTTON", "Start", WS_VISIBLE | WS_CHILD, 210, 10, 60, 20, hwnd, (HMENU)ID_BTN_START, NULL, NULL);
            hBtnStop = CreateWindowA("BUTTON", "Stop", WS_VISIBLE | WS_CHILD | WS_DISABLED, 280, 10, 60, 20, hwnd, (HMENU)ID_BTN_STOP, NULL, NULL);
            hBtnSend = CreateWindowA("BUTTON", "Send Stream", WS_VISIBLE | WS_CHILD | WS_DISABLED, 350, 10, 100, 20, hwnd, (HMENU)ID_BTN_SEND, NULL, NULL);

            CreateWindowA("STATIC", "Exposure:", WS_VISIBLE | WS_CHILD, 10, 70, 70, 20, hwnd, NULL, NULL, NULL);
            hEditExp = CreateWindowA("EDIT", "1000", WS_VISIBLE | WS_CHILD | WS_BORDER, 80, 70, 60, 20, hwnd, (HMENU)ID_EDIT_EXPOSURE, NULL, NULL);

            CreateWindowA("STATIC", "Gain:", WS_VISIBLE | WS_CHILD, 160, 70, 40, 20, hwnd, NULL, NULL, NULL);
            hEditGain = CreateWindowA("EDIT", "0", WS_VISIBLE | WS_CHILD | WS_BORDER, 200, 70, 50, 20, hwnd, (HMENU)ID_EDIT_GAIN, NULL, NULL);
            
            hBtnSet = CreateWindowA("BUTTON", "Apply Settings", WS_VISIBLE | WS_CHILD, 260, 70, 120, 20, hwnd, (HMENU)ID_BTN_SET, NULL, NULL);

            EnumCameras(hComboCam);
            
            g_Sender = new ThreadedSender("", "", 0);
            break;
        }
        case WM_COMMAND: {
            int wmId = LOWORD(wParam);
            if (wmId == ID_BTN_START) {
                char camName[256];
                GetWindowTextA(hComboCam, camName, 256);
                char ipStr[256];
                GetWindowTextA(hEditIP, ipStr, 256);
                char portStr[256];
                GetWindowTextA(hEditPort, portStr, 256);

                g_Sender->SetCameraName(camName);
                g_Sender->SetTarget(ipStr, std::stoi(portStr));

                if (g_Sender->Start()) {
                    // Create and show the NI Vision preview window from the main thread
                    Image* dummy = imaqCreateImage(IMAQ_IMAGE_U8, 0);
                    imaqSetImageSize(dummy, 640, 480);
                    imaqDisplayImage(dummy, 0, TRUE);
                    imaqDispose(dummy);

                    EnableWindow(hBtnStart, FALSE);
                    EnableWindow(hBtnStop, TRUE);
                    EnableWindow(hBtnSend, TRUE);
                    EnableWindow(hComboCam, FALSE);
                    EnableWindow(hEditIP, FALSE);
                    EnableWindow(hEditPort, FALSE);
                    
                    // read back initial settings
                    double exp, gain;
                    if (g_Sender->GetExposure(exp)) {
                        SetWindowTextA(hEditExp, std::to_string(exp).c_str());
                    }
                    if (g_Sender->GetGain(gain)) {
                        SetWindowTextA(hEditGain, std::to_string(gain).c_str());
                    }
                } else {
                    int errCode = g_Sender->GetLastErrorCode();
                    char errMsg[512] = "Failed to start camera.";
                    if (errCode != 0) {
                        char szError[256];
                        IMAQdxGetErrorString(static_cast<IMAQdxError>(errCode), szError, 256);
                        sprintf_s(errMsg, sizeof(errMsg), "Failed to start camera.\nError Code: %d\n%s", errCode, szError);
                    }
                    MessageBoxA(hwnd, errMsg, "Camera Error", MB_ICONERROR);
                }
            } else if (wmId == ID_BTN_STOP) {
                g_Sender->SetSending(false);
                SetWindowTextA(hBtnSend, "Send Stream");
                g_Sender->Stop();
                EnableWindow(hBtnStart, TRUE);
                EnableWindow(hBtnStop, FALSE);
                EnableWindow(hBtnSend, FALSE);
                EnableWindow(hComboCam, TRUE);
                EnableWindow(hEditIP, TRUE);
                EnableWindow(hEditPort, TRUE);
            } else if (wmId == ID_BTN_SEND) {
                if (g_Sender) {
                    bool isSending = g_Sender->IsSending();
                    g_Sender->SetSending(!isSending);
                    SetWindowTextA(hBtnSend, !isSending ? "Stop Sending" : "Send Stream");
                }
            } else if (wmId == ID_BTN_SET) {
                char expStr[256];
                GetWindowTextA(hEditExp, expStr, 256);
                char gainStr[256];
                GetWindowTextA(hEditGain, gainStr, 256);
                
                try {
                    double exp = std::stod(expStr);
                    double gain = std::stod(gainStr);
                    g_Sender->SetExposure(exp);
                    g_Sender->SetGain(gain);
                } catch (...) {}
            }
            break;
        }
        case WM_DESTROY: {
            if (g_Sender) {
                g_Sender->Stop();
                delete g_Sender;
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
    WNDCLASSA wc = {0};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = "XPSenderGUI";
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);

    RegisterClassA(&wc);

    HWND hwnd = CreateWindowA("XPSenderGUI", "XP Sender GUI", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 680, 640, NULL, NULL, hInstance, NULL);
    
    // Set a standard font for all child windows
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

    return (int)msg.wParam;
}
