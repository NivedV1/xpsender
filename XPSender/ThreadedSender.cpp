#include "ThreadedSender.h"

#include <dshow.h>
#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <ctime>
#include <exception>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <vector>
#include <ws2tcpip.h>

#pragma comment(lib, "ws2_32.lib")

// CLSID_NullRenderer is not defined in the old XP-era SDK headers; define it manually.
// {C1F400A4-3F08-11D3-9F0B-006008039E37}
static const CLSID CLSID_NullRenderer = {
    0xC1F400A4, 0x3F08, 0x11D3,
    { 0x9F, 0x0B, 0x00, 0x60, 0x08, 0x03, 0x9E, 0x37 }
};

#define UDP_MAX_PAYLOAD 1400

// SampleGrabber declarations (qedit.h replacement)
struct __declspec(uuid("0579154A-2B53-4994-B0D0-E773148EFF85")) ISampleGrabberCB : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SampleCB(double, IMediaSample*) = 0;
    virtual HRESULT STDMETHODCALLTYPE BufferCB(double, BYTE*, long) = 0;
};

struct __declspec(uuid("6B652FFF-11FE-4fce-92AD-0266B5D7C78F")) ISampleGrabber : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetOneShot(BOOL OneShot) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetMediaType(const AM_MEDIA_TYPE* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetConnectedMediaType(AM_MEDIA_TYPE* pType) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetBufferSamples(BOOL BufferThem) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentBuffer(long* pBufferSize, long* pBuffer) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetCurrentSample(IMediaSample** ppSample) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetCallback(ISampleGrabberCB* pCallback, long WhichMethodToCallback) = 0;
};

// {C1F400A0-3F08-11d3-9F0B-006008039E37}
static const CLSID CLSID_SampleGrabber =
{ 0xc1f400a0, 0x3f08, 0x11d3, { 0x9f, 0x0b, 0x00, 0x60, 0x08, 0x03, 0x9e, 0x37 } };

// Common grayscale-ish subtypes
static const GUID MEDIASUBTYPE_Y800 =
{ 0x30303859, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

static const GUID MEDIASUBTYPE_Y8 =
{ 0x20203859, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

static const GUID MEDIASUBTYPE_GREY =
{ 0x59455247, 0x0000, 0x0010, {0x80,0x00,0x00,0xAA,0x00,0x38,0x9B,0x71} };

#pragma pack(push, 1)
struct PacketHeader {
    uint16_t width;
    uint16_t height;
    uint8_t codec;      // 0 = raw grayscale, 1 = RLE compressed grayscale
    uint8_t reserved0;
    uint16_t reserved1;
    uint32_t frameID;
    uint16_t chunkIndex;
    uint16_t totalChunks;
    uint32_t chunkOffset;
    uint32_t chunkSize;
};
#pragma pack(pop)

enum : uint8_t {
    CODEC_RAW_U8 = 0,
    CODEC_RLE_U8 = 1
};

enum : uint16_t {
    OVERLAY_PROTOCOL_VERSION = 1,
    OVERLAY_PORT = 9001
};

enum : uint8_t {
    OVERLAY_FLAG_ENABLED = 0x01,
    OVERLAY_FLAG_FLIP_X = 0x02,
    OVERLAY_FLAG_FLIP_Y = 0x04,
    OVERLAY_POINT_FLAG_SELECTED = 0x01
};

template <typename T>
static void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

static void FreeMediaTypeSafe(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat != 0 && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
        mt.cbFormat = 0;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

static uint64_t GetTickMs() {
    return static_cast<uint64_t>(GetTickCount());
}

static std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    int sizeNeeded = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (sizeNeeded <= 1) {
        return std::wstring();
    }
    std::wstring out(static_cast<size_t>(sizeNeeded), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], sizeNeeded);
    if (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

namespace {
std::mutex g_logMutex;

std::string GetTimestampString() {
    SYSTEMTIME st;
    GetLocalTime(&st);

    char buffer[64] = {};
    sprintf_s(buffer,
              sizeof(buffer),
              "%04u-%02u-%02u %02u:%02u:%02u.%03u",
              static_cast<unsigned>(st.wYear),
              static_cast<unsigned>(st.wMonth),
              static_cast<unsigned>(st.wDay),
              static_cast<unsigned>(st.wHour),
              static_cast<unsigned>(st.wMinute),
              static_cast<unsigned>(st.wSecond),
              static_cast<unsigned>(st.wMilliseconds));
    return std::string(buffer);
}

std::string GetLogPath() {
    char modulePath[MAX_PATH] = {};
    if (GetModuleFileNameA(NULL, modulePath, MAX_PATH) == 0) {
        return "xpsender_diagnostic.log";
    }

    char* lastSlash = strrchr(modulePath, '\\');
    if (!lastSlash) {
        return "xpsender_diagnostic.log";
    }

    *(lastSlash + 1) = '\0';
    return std::string(modulePath) + "xpsender_diagnostic.log";
}

const char* SourceTypeToString(ThreadedSender::SourceType sourceType) {
    switch (sourceType) {
    case ThreadedSender::SourceType::NI:
        return "NI";
    case ThreadedSender::SourceType::DShow:
        return "DShow";
    case ThreadedSender::SourceType::Simulator:
        return "Simulator";
    default:
        return "Unknown";
    }
}

void LogDiagnostic(ThreadedSender::SourceType sourceType,
                   const char* threadName,
                   const char* operation,
                   const std::string& message,
                   int errorCode = 0) {
    std::lock_guard<std::mutex> lock(g_logMutex);
    std::ofstream out(GetLogPath().c_str(), std::ios::app);
    if (!out) {
        return;
    }

    out << "[" << GetTimestampString() << "]"
        << " [thread=" << (threadName ? threadName : "main") << "]"
        << " [source=" << SourceTypeToString(sourceType) << "]"
        << " [op=" << (operation ? operation : "n/a") << "]";
    if (errorCode != 0) {
        out << " [code=" << errorCode << "]";
    }
    out << " " << message << "\r\n";
}

int LogStructuredException(ThreadedSender::SourceType sourceType,
                           const char* threadName,
                           const char* operation,
                           DWORD code) {
    char buffer[128] = {};
    sprintf_s(buffer, sizeof(buffer), "Structured exception 0x%08lX", static_cast<unsigned long>(code));
    LogDiagnostic(sourceType, threadName, operation, buffer);
    return EXCEPTION_EXECUTE_HANDLER;
}
}  // namespace

static void DrawOverlayMarkers(HDC hdc,
                               int destX,
                               int destY,
                               int destW,
                               int destH,
                               const FrameData& displayFrame,
                               const OverlayRenderState& overlayState) {
    if (!overlayState.enabled || overlayState.points.empty() ||
        overlayState.imageWidth == 0 || overlayState.imageHeight == 0 ||
        displayFrame.width == 0 || displayFrame.height == 0) {
        return;
    }

    const double scaleX = static_cast<double>(destW) / static_cast<double>(displayFrame.width);
    const double scaleY = static_cast<double>(destH) / static_cast<double>(displayFrame.height);
    const int baseRadius = std::max(3, std::min(destW, destH) / 90);

    HPEN normalPen = CreatePen(PS_SOLID, 2, RGB(255, 210, 80));
    HPEN selectedPen = CreatePen(PS_SOLID, 2, RGB(120, 255, 120));
    HBRUSH hollowBrush = static_cast<HBRUSH>(GetStockObject(HOLLOW_BRUSH));
    HGDIOBJ oldPen = SelectObject(hdc, normalPen);
    HGDIOBJ oldBrush = SelectObject(hdc, hollowBrush);

    for (size_t i = 0; i < overlayState.points.size(); ++i) {
        const OverlayPointState& point = overlayState.points[i];
        const int px = destX + static_cast<int>((static_cast<double>(point.x) + 0.5) * scaleX);
        const int py = destY + static_cast<int>((static_cast<double>(point.y) + 0.5) * scaleY);
        const bool selected = (point.flags & OVERLAY_POINT_FLAG_SELECTED) != 0;
        const int radius = selected ? (baseRadius + 4) : baseRadius;

        SelectObject(hdc, selected ? selectedPen : normalPen);
        Ellipse(hdc, px - radius, py - radius, px + radius + 1, py + radius + 1);
    }

    SelectObject(hdc, oldPen);
    SelectObject(hdc, oldBrush);
    DeleteObject(normalPen);
    DeleteObject(selectedPen);
}

static void DrawPreviewGray(HWND hwnd,
                            const FrameData& fd,
                            const OverlayRenderState& overlayState,
                            bool overlayPreviewEnabled) {
    if (!hwnd || fd.width == 0 || fd.height == 0 || fd.pixels.empty()) {
        return;
    }
    const FrameData& displayFrame = fd;

    // Diagnostic logging for the first frame seen
    static bool loggedRes = false;
    if (!loggedRes) {
        std::cout << "Preview: Received first frame. Resolution: " << displayFrame.width << "x" << displayFrame.height << std::endl;
        loggedRes = true;
    }

    HDC hdc = GetDC(hwnd);
    if (!hdc) {
        return;
    }

    RECT rect;
    GetClientRect(hwnd, &rect);
    int winW = rect.right;
    int winH = rect.bottom;

    if (winW <= 0 || winH <= 0) {
        ReleaseDC(hwnd, hdc);
        return;
    }

    // Calculate aspect ratios to preserve them (letterboxing/pillarboxing)
    float winAspect = (float)winW / (float)winH;
    float imgAspect = (float)displayFrame.width / (float)displayFrame.height;

    int destX = 0, destY = 0, destW = winW, destH = winH;

    if (imgAspect > winAspect) {
        destW = winW;
        destH = (int)(winW / imgAspect);
        destY = (winH - destH) / 2;
    } else {
        destH = winH;
        destW = (int)(winH * imgAspect);
        destX = (winW - destW) / 2;
    }

    // Clear background bars (gutters)
    HBRUSH hBlack = (HBRUSH)GetStockObject(BLACK_BRUSH);
    if (destX > 0) {
        RECT rLeft = { 0, 0, destX, winH };
        FillRect(hdc, &rLeft, hBlack);
        RECT rRight = { destX + destW, 0, winW, winH };
        FillRect(hdc, &rRight, hBlack);
    }
    if (destY > 0) {
        RECT rTop = { 0, 0, winW, destY };
        FillRect(hdc, &rTop, hBlack);
        RECT rBottom = { 0, destY + destH, winW, winH };
        FillRect(hdc, &rBottom, hBlack);
    }

    // GDI requires every scanline to be 4-byte aligned.
    // Stride = (Width * BitsPerPixel + 31) / 32 * 4
    int gdiStride = (static_cast<int>(displayFrame.width) * 8 + 31) / 32 * 4;
    const uint8_t* pixelsToDraw = displayFrame.pixels.data();
    std::vector<uint8_t> paddedPixels;

    if (gdiStride != static_cast<int>(displayFrame.width)) {
        // We must pad each row manually because fd.pixels is tightly packed.
        paddedPixels.resize(static_cast<size_t>(gdiStride) * displayFrame.height);
        for (uint32_t y = 0; y < displayFrame.height; ++y) {
            const uint8_t* srcRow = displayFrame.pixels.data() + (y * displayFrame.width);
            uint8_t* dstRow = paddedPixels.data() + (y * gdiStride);
            memcpy(dstRow, srcRow, displayFrame.width);
        }
        pixelsToDraw = paddedPixels.data();
    }

    struct {
        BITMAPINFOHEADER bmiHeader;
        RGBQUAD bmiColors[256];
    } bmi = { 0 };

    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = static_cast<LONG>(displayFrame.width);
    bmi.bmiHeader.biHeight = -static_cast<LONG>(displayFrame.height); // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 8;
    bmi.bmiHeader.biCompression = BI_RGB;

    for (int i = 0; i < 256; ++i) {
        bmi.bmiColors[i].rgbRed = static_cast<BYTE>(i);
        bmi.bmiColors[i].rgbGreen = static_cast<BYTE>(i);
        bmi.bmiColors[i].rgbBlue = static_cast<BYTE>(i);
        bmi.bmiColors[i].rgbReserved = 0;
    }

    SetStretchBltMode(hdc, COLORONCOLOR);
    StretchDIBits(
        hdc,
        destX,
        destY,
        destW,
        destH,
        0,
        0,
        static_cast<int>(displayFrame.width),
        static_cast<int>(displayFrame.height),
        pixelsToDraw,
        reinterpret_cast<BITMAPINFO*>(&bmi),
        DIB_RGB_COLORS,
        SRCCOPY);

    if (overlayPreviewEnabled) {
        DrawOverlayMarkers(hdc, destX, destY, destW, destH, displayFrame, overlayState);
    }

    ReleaseDC(hwnd, hdc);
}

void ThreadedSender::RequestSnapshot(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_snapshotPath = path;
    m_saveSnapshotRequested = true;
    LogDiagnostic(m_sourceType, "main", "snapshot.request", "Snapshot requested: " + path);
}

void ThreadedSender::StartRecording(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_recMutex);
    m_aviPath = path;
    if (m_aviSession) {
        imaqCloseAVI(m_aviSession);
        m_aviSession = 0;
    }
    m_isRecording = true;
    LogDiagnostic(m_sourceType, "main", "recording.start", "Recording requested: " + path);
}

void ThreadedSender::StopRecording() {
    std::lock_guard<std::mutex> lock(m_recMutex);
    m_isRecording = false;
    if (m_aviSession) {
        imaqCloseAVI(m_aviSession);
        m_aviSession = 0;
    }
    LogDiagnostic(m_sourceType, "main", "recording.stop", "Recording stopped.");
}

ThreadedSender::ThreadedSender(const char* cameraName, const char* targetIP, int targetPort)
    : m_cameraName(cameraName ? cameraName : ""),
      m_sourceDeviceId(cameraName ? cameraName : ""),
      m_targetIP(targetIP ? targetIP : ""),
      m_targetPort(targetPort),
      m_running(false),
      m_session(0),
      m_udpSocket(INVALID_SOCKET),
      m_overlaySocket(INVALID_SOCKET) {

    if (m_sourceDeviceId == "SIMULATOR") {
        m_sourceType = SourceType::Simulator;
    }

    // Init Winsock
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    m_udpSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_udpSocket == INVALID_SOCKET) {
        std::cerr << "Failed to create socket." << std::endl;
    }

    m_overlaySocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_overlaySocket != INVALID_SOCKET) {
        BOOL reuseAddr = TRUE;
        setsockopt(m_overlaySocket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuseAddr), sizeof(reuseAddr));
        u_long nonBlocking = 1;
        ioctlsocket(m_overlaySocket, FIONBIO, &nonBlocking);

        sockaddr_in overlayAddr;
        std::memset(&overlayAddr, 0, sizeof(overlayAddr));
        overlayAddr.sin_family = AF_INET;
        overlayAddr.sin_port = htons(OVERLAY_PORT);
        overlayAddr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (::bind(m_overlaySocket, reinterpret_cast<sockaddr*>(&overlayAddr), sizeof(overlayAddr)) == SOCKET_ERROR) {
            LogDiagnostic(m_sourceType, "main", "overlay.bind", "Overlay UDP bind failed.", WSAGetLastError());
            closesocket(m_overlaySocket);
            m_overlaySocket = INVALID_SOCKET;
        } else {
            LogDiagnostic(m_sourceType, "main", "overlay.bind", "Overlay UDP listener bound on port 9001.");
        }
    } else {
        LogDiagnostic(m_sourceType, "main", "overlay.socket", "Failed to create overlay UDP socket.", WSAGetLastError());
    }

    memset(&m_destAddr, 0, sizeof(m_destAddr));
    m_destAddr.sin_family = AF_INET;
    m_destAddr.sin_port = htons(m_targetPort);
    m_destAddr.sin_addr.s_addr = inet_addr(m_targetIP.c_str());

    // Allocate NI Image Pool
    for (int i = 0; i < POOL_SIZE; ++i) {
        Image* img = imaqCreateImage(IMAQ_IMAGE_U8, 0);
        m_imagePool.push_back(img);
        m_freeImages.push(img);
    }
}

ThreadedSender::~ThreadedSender() {
    Stop();

    if (m_udpSocket != INVALID_SOCKET) {
        closesocket(m_udpSocket);
    }
    if (m_overlaySocket != INVALID_SOCKET) {
        closesocket(m_overlaySocket);
    }
    WSACleanup();

    for (Image* img : m_imagePool) {
        imaqDispose(img);
    }
}

OverlayRenderState ThreadedSender::GetOverlayStateSnapshot() const {
    std::lock_guard<std::mutex> lock(m_overlayMutex);
    return m_overlayState;
}

void ThreadedSender::PollOverlayPackets() {
    if (m_overlaySocket == INVALID_SOCKET) {
        return;
    }

    char recvBuffer[2048];
    sockaddr_in senderAddr;
    int senderLen = sizeof(senderAddr);

    while (true) {
        std::memset(&senderAddr, 0, sizeof(senderAddr));
        senderLen = sizeof(senderAddr);
        const int received = recvfrom(m_overlaySocket,
                                      recvBuffer,
                                      sizeof(recvBuffer),
                                      0,
                                      reinterpret_cast<sockaddr*>(&senderAddr),
                                      &senderLen);
        if (received == SOCKET_ERROR) {
            const int err = WSAGetLastError();
            if (err != WSAEWOULDBLOCK) {
                LogDiagnostic(m_sourceType, "capture", "overlay.recv", "Overlay recvfrom failed.", err);
            }
            break;
        }

        if (received < static_cast<int>(sizeof(OverlayPacketHeader))) {
            continue;
        }

        const OverlayPacketHeader* header = reinterpret_cast<const OverlayPacketHeader*>(recvBuffer);
        if (std::memcmp(header->magic, "XPOL", 4) != 0 || header->version != OVERLAY_PROTOCOL_VERSION) {
            continue;
        }

        const int expectedSize = static_cast<int>(sizeof(OverlayPacketHeader) +
            static_cast<size_t>(header->pointCount) * sizeof(OverlayPointPacket));
        if (received < expectedSize) {
            continue;
        }

        OverlayRenderState nextState;
        nextState.enabled = (header->flags & OVERLAY_FLAG_ENABLED) != 0;
        nextState.imageWidth = header->imageWidth;
        nextState.imageHeight = header->imageHeight;
        nextState.rotationDegrees = header->rotationDegrees;
        nextState.flipX = (header->flags & OVERLAY_FLAG_FLIP_X) != 0;
        nextState.flipY = (header->flags & OVERLAY_FLAG_FLIP_Y) != 0;
        nextState.frameId = header->frameId;
        nextState.lastUpdateTickMs = GetTickMs();

        const OverlayPointPacket* points = reinterpret_cast<const OverlayPointPacket*>(recvBuffer + sizeof(OverlayPacketHeader));
        nextState.points.reserve(header->pointCount);
        for (uint16_t i = 0; i < header->pointCount; ++i) {
            OverlayPointState point;
            point.x = points[i].x;
            point.y = points[i].y;
            point.flags = points[i].flags;
            nextState.points.push_back(point);
        }

        {
            std::lock_guard<std::mutex> lock(m_overlayMutex);
            m_overlayState = nextState;
        }
    }

    std::lock_guard<std::mutex> lock(m_overlayMutex);
    if (m_overlayState.enabled && (GetTickMs() - m_overlayState.lastUpdateTickMs) > 1500) {
        m_overlayState = OverlayRenderState();
    }
}

bool ThreadedSender::Start() {
    m_lastError = 0;
    m_stopRequested = false;
    {
        std::lock_guard<std::mutex> lock(m_overlayMutex);
        m_overlayState = OverlayRenderState();
    }
    LogDiagnostic(m_sourceType, "main", "start.begin", "Start requested.");

    m_isSimulated = (m_sourceType == SourceType::Simulator);

    if (m_sourceType == SourceType::NI) {
        int status = IMAQdxOpenCamera(m_sourceDeviceId.c_str(), IMAQdxCameraControlModeController, &m_session);
        if (status != 0) {
            m_lastError = status;
            std::cerr << "Camera open failed: " << m_sourceDeviceId << ", error " << status << "\n";
            LogDiagnostic(m_sourceType, "main", "ni.open", "IMAQdxOpenCamera failed.", status);
            return false;
        }
        LogDiagnostic(m_sourceType, "main", "ni.open", "IMAQdxOpenCamera succeeded.");

        status = IMAQdxConfigureGrab(m_session);
        if (status != 0) {
            m_lastError = status;
            std::cerr << "Configure grab failed\n";
            LogDiagnostic(m_sourceType, "main", "ni.configure", "IMAQdxConfigureGrab failed.", status);
            IMAQdxCloseCamera(m_session);
            m_session = 0;
            return false;
        }
        LogDiagnostic(m_sourceType, "main", "ni.configure", "IMAQdxConfigureGrab succeeded.");

        status = IMAQdxStartAcquisition(m_session);
        if (status != 0) {
            m_lastError = status;
            std::cerr << "Start acquisition failed\n";
            LogDiagnostic(m_sourceType, "main", "ni.start", "IMAQdxStartAcquisition failed.", status);
            IMAQdxCloseCamera(m_session);
            m_session = 0;
            return false;
        }
        LogDiagnostic(m_sourceType, "main", "ni.start", "IMAQdxStartAcquisition succeeded.");
    }

    m_running = true;
    try {
        m_captureThread = std::thread(&ThreadedSender::CaptureLogc, this);
        m_sendThread = std::thread(&ThreadedSender::SendLogic, this);
    } catch (const std::exception& ex) {
        LogDiagnostic(m_sourceType, "main", "start.threads", std::string("Thread creation failed: ") + ex.what());
        m_running = false;
        m_stopRequested = true;
        m_queueCond.notify_all();
        m_poolCond.notify_all();
        if (m_captureThread.joinable()) {
            m_captureThread.join();
        }
        if (m_sendThread.joinable()) {
            m_sendThread.join();
        }
        if (m_sourceType == SourceType::NI && m_session != 0) {
            IMAQdxStopAcquisition(m_session);
            IMAQdxCloseCamera(m_session);
            m_session = 0;
        }
        return false;
    } catch (...) {
        LogDiagnostic(m_sourceType, "main", "start.threads", "Thread creation failed with unknown exception.");
        m_running = false;
        m_stopRequested = true;
        m_queueCond.notify_all();
        m_poolCond.notify_all();
        if (m_captureThread.joinable()) {
            m_captureThread.join();
        }
        if (m_sendThread.joinable()) {
            m_sendThread.join();
        }
        if (m_sourceType == SourceType::NI && m_session != 0) {
            IMAQdxStopAcquisition(m_session);
            IMAQdxCloseCamera(m_session);
            m_session = 0;
        }
        return false;
    }

    std::cout << "ThreadedSender started." << std::endl;
    LogDiagnostic(m_sourceType, "main", "start.complete", "ThreadedSender started.");
    return true;
}

void ThreadedSender::Stop() {
    const bool captureJoinable = m_captureThread.joinable();
    const bool sendJoinable = m_sendThread.joinable();
    if (!m_running && !captureJoinable && !sendJoinable && m_session == 0) {
        return;
    }

    LogDiagnostic(m_sourceType, "main", "stop.begin", "Stop requested.");
    m_stopRequested = true;
    m_running = false;
    m_queueCond.notify_all();
    m_poolCond.notify_all();
    {
        std::lock_guard<std::mutex> lock(m_overlayMutex);
        m_overlayState = OverlayRenderState();
    }

    if (m_sourceType == SourceType::NI && m_session != 0) {
        IMAQdxStopAcquisition(m_session);
    }

    if (m_captureThread.joinable()) {
        HANDLE hCapture = (HANDLE)m_captureThread.native_handle();
        while (MsgWaitForMultipleObjects(1, &hCapture, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }
        m_captureThread.join();
    }

    if (m_sendThread.joinable()) {
        HANDLE hSend = (HANDLE)m_sendThread.native_handle();
        while (MsgWaitForMultipleObjects(1, &hSend, FALSE, INFINITE, QS_ALLINPUT) == WAIT_OBJECT_0 + 1) {
            MSG msg;
            while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageA(&msg);
            }
        }
        m_sendThread.join();
    }

    if (m_session != 0) {
        IMAQdxCloseCamera(m_session);
        m_session = 0;
    }

    {
        std::lock_guard<std::mutex> lock(m_recMutex);
        m_isRecording = false;
        if (m_aviSession) {
            imaqCloseAVI(m_aviSession);
            m_aviSession = 0;
        }
    }

    std::cout << "ThreadedSender stopped." << std::endl;
    LogDiagnostic(m_sourceType, "main", "stop.complete", "ThreadedSender stopped.");
}

bool ThreadedSender::SetExposure(double exposure) {
    if (m_sourceType != SourceType::NI || m_isSimulated || m_session == 0) {
        return false;
    }

    // According to the guide, if we want to set manual exposure, we should ideally ensure 
    // ExposureAuto is Off. However, we'll try to set the attribute directly first.
    int status = IMAQdxSetAttribute(m_session, "ExposureTimeAbs", IMAQdxValueTypeF64, exposure);
    if (status != 0) {
        // Fallback for some cameras that use microseconds as integers
        long long expRaw = (long long)exposure;
        status = IMAQdxSetAttribute(m_session, "ExposureTimeRaw", IMAQdxValueTypeI64, expRaw);
    }
    
    if (status == 0) {
        m_exposure = exposure;
    }
    return (status == 0);
}

bool ThreadedSender::SetExposureAuto(ExposureAutoMode mode) {
    if (m_sourceType != SourceType::NI || m_isSimulated || m_session == 0) {
        return false;
    }

    const char* modeStr = "Off";
    if (mode == ExposureAutoMode::Once) modeStr = "Once";
    else if (mode == ExposureAutoMode::Continuous) modeStr = "Continuous";

    int status = IMAQdxSetAttribute(m_session, "ExposureAuto", IMAQdxValueTypeString, modeStr);
    return (status == 0);
}

bool ThreadedSender::GetExposureAuto(ExposureAutoMode& mode) {
    if (m_sourceType != SourceType::NI || m_session == 0) {
        return false;
    }

    char modeStr[64] = {0};
    int status = IMAQdxGetAttribute(m_session, "ExposureAuto", IMAQdxValueTypeString, modeStr);
    if (status == 0) {
        std::string s(modeStr);
        if (s == "Continuous") mode = ExposureAutoMode::Continuous;
        else if (s == "Once") mode = ExposureAutoMode::Once;
        else mode = ExposureAutoMode::Off;
        return true;
    }
    return false;
}

bool ThreadedSender::GetExposure(double& exposure) {
    if (m_sourceType != SourceType::NI || m_session == 0) {
        return false;
    }

    int status = IMAQdxGetAttribute(m_session, "ExposureTimeAbs", IMAQdxValueTypeF64, &exposure);
    if (status != 0) {
        long long expRaw = 0;
        status = IMAQdxGetAttribute(m_session, "ExposureTimeRaw", IMAQdxValueTypeI64, &expRaw);
        if (status == 0) {
            exposure = (double)expRaw;
        }
    }
    return (status == 0);
}

bool ThreadedSender::SetGain(double gain) {
    if (m_sourceType != SourceType::NI || m_session == 0) {
        return false;
    }

    int status = IMAQdxSetAttribute(m_session, "Gain", IMAQdxValueTypeF64, gain);
    if (status != 0) {
        long long gainRaw = (long long)gain;
        status = IMAQdxSetAttribute(m_session, "GainRaw", IMAQdxValueTypeI64, gainRaw);
    }
    return (status == 0);
}

bool ThreadedSender::GetGain(double& gain) {
    if (m_sourceType != SourceType::NI || m_session == 0) {
        return false;
    }

    int status = IMAQdxGetAttribute(m_session, "Gain", IMAQdxValueTypeF64, &gain);
    if (status != 0) {
        long long gainRaw = 0;
        status = IMAQdxGetAttribute(m_session, "GainRaw", IMAQdxValueTypeI64, &gainRaw);
        if (status == 0) {
            gain = (double)gainRaw;
        }
    }
    return (status == 0);
}

bool ThreadedSender::TakeSnapshotRequest(std::string& path) {
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    if (!m_saveSnapshotRequested) {
        return false;
    }

    path = m_snapshotPath;
    m_saveSnapshotRequested = false;
    return true;
}

void ThreadedSender::PushFrame(FrameData& fd) {
    bool dropped = false;
    size_t queueSize = 0;
    {
        std::unique_lock<std::mutex> lock(m_queueMutex);
        if (m_frameQueue.size() >= MAX_FRAME_QUEUE) {
            m_frameQueue.pop();
            dropped = true;
        }
        m_frameQueue.push(std::move(fd));
        queueSize = m_frameQueue.size();
    }
    m_queueCond.notify_one();

    if (dropped) {
        static LONG s_dropLogCounter = 0;
        const LONG count = InterlockedIncrement(&s_dropLogCounter);
        if ((count % 25) == 1) {
            std::ostringstream oss;
            oss << "Frame queue full, dropped oldest frame. queueSize=" << queueSize;
            LogDiagnostic(m_sourceType, "capture", "queue.push", oss.str());
        }
    }
}

Image* ThreadedSender::GetFreeImage() {
    std::unique_lock<std::mutex> lock(m_poolMutex);
    m_poolCond.wait(lock, [this]() { return !m_freeImages.empty() || !m_running; });
    if (!m_running && m_freeImages.empty()) {
        return nullptr;
    }

    Image* img = m_freeImages.front();
    m_freeImages.pop();
    return img;
}

void ThreadedSender::ReturnImage(Image* img) {
    std::unique_lock<std::mutex> lock(m_poolMutex);
    m_freeImages.push(img);
    m_poolCond.notify_one();
}

bool ThreadedSender::InitDShowCapture() {
    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, NULL, CLSCTX_INPROC_SERVER, IID_IGraphBuilder, (void**)&m_graph);
    if (FAILED(hr)) {
        std::cerr << "DShow: Failed to create FilterGraph." << std::endl;
        return false;
    }

    hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, NULL, CLSCTX_INPROC_SERVER, IID_ICaptureGraphBuilder2, (void**)&m_captureBuilder);
    if (FAILED(hr)) {
        std::cerr << "DShow: Failed to create CaptureGraphBuilder2." << std::endl;
        return false;
    }

    hr = m_captureBuilder->SetFiltergraph(m_graph);
    if (FAILED(hr)) {
        std::cerr << "DShow: SetFiltergraph failed." << std::endl;
        return false;
    }

    IBindCtx* bindCtx = nullptr;
    IMoniker* moniker = nullptr;
    ULONG eaten = 0;

    hr = CreateBindCtx(0, &bindCtx);
    if (FAILED(hr)) {
        std::cerr << "DShow: CreateBindCtx failed." << std::endl;
        return false;
    }

    std::wstring wMoniker = Utf8ToWide(m_sourceDeviceId);
    if (wMoniker.empty()) {
        SafeRelease(bindCtx);
        std::cerr << "DShow: Invalid UTF-8 moniker string." << std::endl;
        return false;
    }
    hr = MkParseDisplayName(bindCtx, wMoniker.c_str(), &eaten, &moniker);
    if (FAILED(hr) || !moniker) {
        SafeRelease(bindCtx);
        std::cerr << "DShow: MkParseDisplayName failed for device moniker." << std::endl;
        return false;
    }

    hr = moniker->BindToObject(0, 0, IID_IBaseFilter, (void**)&m_sourceFilter);
    SafeRelease(moniker);
    SafeRelease(bindCtx);
    if (FAILED(hr) || !m_sourceFilter) {
        std::cerr << "DShow: BindToObject source filter failed." << std::endl;
        return false;
    }

    hr = m_graph->AddFilter(m_sourceFilter, L"Video Capture Source");
    if (FAILED(hr)) {
        std::cerr << "DShow: Add source filter failed." << std::endl;
        return false;
    }

    hr = CoCreateInstance(CLSID_SampleGrabber, NULL, CLSCTX_INPROC_SERVER, __uuidof(ISampleGrabber), (void**)&m_sampleGrabber);
    if (FAILED(hr) || !m_sampleGrabber) {
        std::cerr << "DShow: Failed to create SampleGrabber." << std::endl;
        return false;
    }

    hr = m_sampleGrabber->QueryInterface(IID_IBaseFilter, (void**)&m_grabberFilter);
    if (FAILED(hr) || !m_grabberFilter) {
        std::cerr << "DShow: QueryInterface IBaseFilter on SampleGrabber failed." << std::endl;
        return false;
    }

    hr = m_graph->AddFilter(m_grabberFilter, L"Sample Grabber");
    if (FAILED(hr)) {
        std::cerr << "DShow: Add SampleGrabber filter failed." << std::endl;
        return false;
    }

    AM_MEDIA_TYPE mt;
    ZeroMemory(&mt, sizeof(mt));
    mt.majortype = MEDIATYPE_Video;
    mt.subtype = GUID_NULL;
    mt.formattype = FORMAT_VideoInfo;

    hr = m_sampleGrabber->SetMediaType(&mt);
    if (FAILED(hr)) {
        std::cerr << "DShow: SetMediaType failed." << std::endl;
        return false;
    }

    hr = m_sampleGrabber->SetOneShot(FALSE);
    if (FAILED(hr)) {
        std::cerr << "DShow: SetOneShot failed." << std::endl;
        return false;
    }

    hr = m_sampleGrabber->SetBufferSamples(TRUE);
    if (FAILED(hr)) {
        std::cerr << "DShow: SetBufferSamples failed." << std::endl;
        return false;
    }

    hr = CoCreateInstance(CLSID_NullRenderer, NULL, CLSCTX_INPROC_SERVER, IID_IBaseFilter, (void**)&m_nullRenderer);
    if (FAILED(hr) || !m_nullRenderer) {
        std::cerr << "DShow: Failed to create NullRenderer." << std::endl;
        return false;
    }

    hr = m_graph->AddFilter(m_nullRenderer, L"Null Renderer");
    if (FAILED(hr)) {
        std::cerr << "DShow: Add NullRenderer failed." << std::endl;
        return false;
    }

    hr = m_captureBuilder->RenderStream(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, m_sourceFilter, m_grabberFilter, m_nullRenderer);
    if (FAILED(hr)) {
        std::cerr << "DShow: RenderStream failed." << std::endl;
        return false;
    }

    AM_MEDIA_TYPE connected;
    ZeroMemory(&connected, sizeof(connected));
    hr = m_sampleGrabber->GetConnectedMediaType(&connected);
    if (FAILED(hr)) {
        std::cerr << "DShow: GetConnectedMediaType failed." << std::endl;
        return false;
    }

    m_dshowWidth = 0;
    m_dshowHeight = 0;
    m_dshowStride = 0;
    m_dshowBottomUp = false;
    m_dshowSubtype = connected.subtype;

    if (connected.formattype == FORMAT_VideoInfo && connected.cbFormat >= sizeof(VIDEOINFOHEADER) && connected.pbFormat) {
        VIDEOINFOHEADER* vih = reinterpret_cast<VIDEOINFOHEADER*>(connected.pbFormat);
        m_dshowWidth = vih->bmiHeader.biWidth;
        m_dshowHeight = std::abs(vih->bmiHeader.biHeight);
        m_dshowBottomUp = (vih->bmiHeader.biHeight > 0);

        int bitCount = vih->bmiHeader.biBitCount;
        if (bitCount > 0) {
            m_dshowStride = ((m_dshowWidth * bitCount + 31) / 32) * 4;
        }
        if (m_dshowStride <= 0) {
            if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_YUY2)) {
                m_dshowStride = m_dshowWidth * 2;
            } else {
                m_dshowStride = m_dshowWidth;
            }
        }
    }

    FreeMediaTypeSafe(connected);

    if (m_dshowWidth <= 0 || m_dshowHeight <= 0) {
        std::cerr << "DShow: Invalid connected frame size." << std::endl;
        return false;
    }

    hr = m_graph->QueryInterface(IID_IMediaControl, (void**)&m_mediaControl);
    if (FAILED(hr) || !m_mediaControl) {
        std::cerr << "DShow: Query IMediaControl failed." << std::endl;
        return false;
    }

    hr = m_graph->QueryInterface(IID_IMediaEventEx, (void**)&m_mediaEvent);
    if (FAILED(hr) || !m_mediaEvent) {
        std::cerr << "DShow: Query IMediaEventEx failed." << std::endl;
        return false;
    }

    hr = m_mediaControl->Run();
    if (FAILED(hr)) {
        std::cerr << "DShow: Run failed." << std::endl;
        return false;
    }

    return true;
}

void ThreadedSender::ShutdownDShowCapture() {
    if (m_mediaControl) {
        m_mediaControl->Stop();
    }

    SafeRelease(m_mediaEvent);
    SafeRelease(m_mediaControl);
    SafeRelease(m_sampleGrabber);
    SafeRelease(m_nullRenderer);
    SafeRelease(m_grabberFilter);
    SafeRelease(m_sourceFilter);
    SafeRelease(m_captureBuilder);
    SafeRelease(m_graph);

    m_dshowWidth = 0;
    m_dshowHeight = 0;
    m_dshowStride = 0;
    m_dshowBottomUp = false;
}

bool ThreadedSender::GrabDShowFrame(FrameData& fd) {
    if (!m_sampleGrabber || m_dshowWidth <= 0 || m_dshowHeight <= 0) {
        return false;
    }

    long cb = 0;
    HRESULT hr = m_sampleGrabber->GetCurrentBuffer(&cb, NULL);
    if (FAILED(hr)) {
        // Log once every 100 failures to avoid spamming
        static int failCount = 0;
        if (failCount++ % 100 == 0) {
            std::cerr << "DShow: GetCurrentBuffer (size) failed: 0x" << std::hex << hr << std::dec << std::endl;
        }
        return false;
    }
    if (cb <= 0) return false;

    std::vector<uint8_t> sample(static_cast<size_t>(cb));
    hr = m_sampleGrabber->GetCurrentBuffer(&cb, reinterpret_cast<long*>(sample.data()));
    if (FAILED(hr)) {
        std::cerr << "DShow: GetCurrentBuffer (data) failed: 0x" << std::hex << hr << std::dec << std::endl;
        return false;
    }

    const int width = static_cast<int>(m_dshowWidth);
    const int height = static_cast<int>(m_dshowHeight);
    const int outSize = width * height;

    fd.pixels.resize(static_cast<size_t>(outSize));
    fd.width = static_cast<uint32_t>(width);
    fd.height = static_cast<uint32_t>(height);

    if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_Y800) || IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_Y8) || IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_GREY)) {
        for (int y = 0; y < height; ++y) {
            const int srcY = m_dshowBottomUp ? (height - 1 - y) : y;
            const uint8_t* src = sample.data() + srcY * m_dshowStride;
            uint8_t* dst = fd.pixels.data() + y * width;
            memcpy(dst, src, static_cast<size_t>(width));
        }
        return true;
    }

    if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_YUY2)) {
        for (int y = 0; y < height; ++y) {
            const int srcY = m_dshowBottomUp ? (height - 1 - y) : y;
            const uint8_t* src = sample.data() + srcY * m_dshowStride;
            uint8_t* dst = fd.pixels.data() + y * width;
            for (int x = 0; x < width; ++x) {
                dst[x] = src[x * 2]; // YUY2: Y0 U0 Y1 V0
            }
        }
        return true;
    }

    if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_RGB24)) {
        const int srcStride = (m_dshowStride > 0) ? m_dshowStride : (width * 3);
        for (int y = 0; y < height; ++y) {
            const int srcY = m_dshowBottomUp ? (height - 1 - y) : y;
            const uint8_t* src = sample.data() + srcY * srcStride;
            uint8_t* dst = fd.pixels.data() + y * width;
            for (int x = 0; x < width; ++x) {
                const uint8_t b = src[x * 3 + 0];
                const uint8_t g = src[x * 3 + 1];
                const uint8_t r = src[x * 3 + 2];
                dst[x] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b) >> 8);
            }
        }
        return true;
    }

    // RGB32 / ARGB / BGRA (4 bytes per pixel) - most integrated webcams use this
    if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_RGB32) ||
        IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_ARGB32)) {
        const int srcStride = (m_dshowStride > 0) ? m_dshowStride : (width * 4);
        for (int y = 0; y < height; ++y) {
            const int srcY = m_dshowBottomUp ? (height - 1 - y) : y;
            const uint8_t* src = sample.data() + srcY * srcStride;
            uint8_t* dst = fd.pixels.data() + y * width;
            for (int x = 0; x < width; ++x) {
                // DirectShow RGB32 is stored as B G R X (little-endian XRGB)
                const uint8_t b = src[x * 4 + 0];
                const uint8_t g = src[x * 4 + 1];
                const uint8_t r = src[x * 4 + 2];
                dst[x] = static_cast<uint8_t>((77 * r + 150 * g + 29 * b) >> 8);
            }
        }
        return true;
    }

    // NV12: Y plane followed by interleaved UV plane (common on laptop webcams)
    if (IsEqualGUID(m_dshowSubtype, MEDIASUBTYPE_NV12)) {
        const int srcStride = (m_dshowStride > 0) ? m_dshowStride : width;
        for (int y = 0; y < height; ++y) {
            const int srcY = m_dshowBottomUp ? (height - 1 - y) : y;
            const uint8_t* src = sample.data() + srcY * srcStride;
            uint8_t* dst = fd.pixels.data() + y * width;
            memcpy(dst, src, static_cast<size_t>(width)); // Just grab Y luma plane
        }
        return true;
    }

    // Unsupported subtype - log GUID so user can report it
    {
        char guidStr[64];
        const GUID& sg = m_dshowSubtype;
        sprintf_s(guidStr, sizeof(guidStr),
            "{%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
            sg.Data1, sg.Data2, sg.Data3,
            sg.Data4[0], sg.Data4[1], sg.Data4[2], sg.Data4[3],
            sg.Data4[4], sg.Data4[5], sg.Data4[6], sg.Data4[7]);
        std::cerr << "DShow: Unsupported pixel format " << guidStr
                  << " - cannot convert to grayscale." << std::endl;
    }
    return false;
}

void ThreadedSender::CaptureLogc() {
    __try {
        CaptureLogicImpl();
    }
    __except (LogStructuredException(m_sourceType, "capture", "capture.seh", GetExceptionCode())) {
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
        m_poolCond.notify_all();
    }
}

void ThreadedSender::CaptureLogicImpl() {
    try {
    LogDiagnostic(m_sourceType, "capture", "capture.start", "Capture thread started.");

    uint32_t frameID = 0;

    if (m_sourceType == SourceType::DShow) {
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        const bool comOk = SUCCEEDED(hr) || hr == RPC_E_CHANGED_MODE;
        if (!comOk) {
            LogDiagnostic(m_sourceType, "capture", "dshow.coinit", "CoInitializeEx failed.");
            return;
        }

        if (!InitDShowCapture()) {
            LogDiagnostic(m_sourceType, "capture", "dshow.init", "DirectShow capture init failed.");
            ShutdownDShowCapture();
            if (SUCCEEDED(hr)) {
                CoUninitialize();
            }
            return;
        }

        while (m_running) {
            FrameData fd;
            if (!GrabDShowFrame(fd)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            fd.seqNum = frameID++;

            std::string snapshotPath;
            const bool wantSnapshot = TakeSnapshotRequest(snapshotPath);
            const bool wantRecording = m_isRecording.load();
            if (wantSnapshot || wantRecording) {
                Image* tempImg = imaqCreateImage(IMAQ_IMAGE_U8, 0);
                if (!tempImg) {
                    LogDiagnostic(m_sourceType, "capture", "dshow.image", "Failed to allocate temporary image for snapshot/recording.");
                } else {
                    imaqSetImageSize(tempImg, fd.width, fd.height);
                    imaqArrayToImage(tempImg, fd.pixels.data(), fd.width, fd.height);

                    if (wantSnapshot) {
                        const int ok = imaqWriteBMPFile(tempImg, snapshotPath.c_str(), 0, NULL);
                        if (!ok) {
                            LogDiagnostic(m_sourceType, "capture", "snapshot.write", "Snapshot failed: " + snapshotPath, imaqGetLastError());
                        } else {
                            LogDiagnostic(m_sourceType, "capture", "snapshot.write", "Snapshot saved: " + snapshotPath);
                        }
                    }

                    if (wantRecording) {
                        std::lock_guard<std::mutex> lock(m_recMutex);
                        if (!m_aviSession && !m_aviPath.empty() && m_isRecording) {
                            m_aviSession = imaqCreateAVI(m_aviPath.c_str(), NULL, 100, 15, 0);
                            if (!m_aviSession) {
                                LogDiagnostic(m_sourceType, "capture", "recording.open", "AVI create failed: " + m_aviPath, imaqGetLastError());
                            } else {
                                LogDiagnostic(m_sourceType, "capture", "recording.open", "AVI recording started: " + m_aviPath);
                            }
                        }
                        if (m_aviSession) {
                            const int ok = imaqWriteAVIFrame(tempImg, m_aviSession, NULL, 0);
                            if (!ok) {
                                LogDiagnostic(m_sourceType, "capture", "recording.write", "AVI write failed.", imaqGetLastError());
                            }
                        }
                    }
                    imaqDispose(tempImg);
                }
            }

            PollOverlayPackets();
            if (m_previewHWND) {
                DrawPreviewGray(m_previewHWND, fd, GetOverlayStateSnapshot(), IsOverlayPreviewEnabled());
            }

            PushFrame(fd);
        }

        ShutdownDShowCapture();
        if (SUCCEEDED(hr)) {
            CoUninitialize();
        }
        LogDiagnostic(m_sourceType, "capture", "capture.stop", "Capture thread stopped.");
        return;
    }

    LONG niGrabFailureCount = 0;
    LONG niInfoFailureCount = 0;

    while (m_running) {
        FrameData fd;

        if (m_isSimulated) {
            fd.width = 640;
            fd.height = 480;
            fd.pixels.assign(fd.width * fd.height, 50);

            const int row = (frameID * 5) % fd.height;
            const int wipeHeight = std::min(20, static_cast<int>(fd.height) - row);
            for (int r = 0; r < wipeHeight; ++r) {
                uint8_t* dst = fd.pixels.data() + static_cast<size_t>(row + r) * fd.width;
                memset(dst, 255, fd.width);
            }

            std::string snapshotPath;
            const bool wantSnapshot = TakeSnapshotRequest(snapshotPath);
            const bool wantRecording = m_isRecording.load();
            if (wantSnapshot || wantRecording) {
                Image* tempImg = imaqCreateImage(IMAQ_IMAGE_U8, 0);
                if (tempImg) {
                    imaqSetImageSize(tempImg, fd.width, fd.height);
                    imaqArrayToImage(tempImg, fd.pixels.data(), fd.width, fd.height);

                    if (wantSnapshot) {
                        const int ok = imaqWriteBMPFile(tempImg, snapshotPath.c_str(), 0, NULL);
                        if (!ok) {
                            LogDiagnostic(m_sourceType, "capture", "snapshot.write", "Snapshot failed: " + snapshotPath, imaqGetLastError());
                        }
                    }

                    if (wantRecording) {
                        std::lock_guard<std::mutex> lock(m_recMutex);
                        if (!m_aviSession && !m_aviPath.empty() && m_isRecording) {
                            m_aviSession = imaqCreateAVI(m_aviPath.c_str(), NULL, 100, 15, 0);
                            if (!m_aviSession) {
                                LogDiagnostic(m_sourceType, "capture", "recording.open", "AVI create failed: " + m_aviPath, imaqGetLastError());
                            }
                        }
                        if (m_aviSession) {
                            const int ok = imaqWriteAVIFrame(tempImg, m_aviSession, NULL, 0);
                            if (!ok) {
                                LogDiagnostic(m_sourceType, "capture", "recording.write", "AVI write failed.", imaqGetLastError());
                            }
                        }
                    }
                    imaqDispose(tempImg);
                }
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(33));
        } else {
            Image* img = GetFreeImage();
            if (!img) {
                break;
            }

            uInt32 actualBufferNumber = 0;
            const int status = IMAQdxGrab(m_session, img, 1, &actualBufferNumber);
            if (status != 0) {
                ReturnImage(img);
                m_lastError = status;
                const LONG failCount = InterlockedIncrement(&niGrabFailureCount);
                if ((failCount % 25) == 1) {
                    std::ostringstream oss;
                    oss << "IMAQdxGrab failed. count=" << failCount;
                    LogDiagnostic(m_sourceType, "capture", "ni.grab", oss.str(), status);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            niGrabFailureCount = 0;

            std::string snapshotPath;
            const bool wantSnapshot = TakeSnapshotRequest(snapshotPath);
            if (wantSnapshot) {
                const int ok = imaqWriteBMPFile(img, snapshotPath.c_str(), 0, NULL);
                if (!ok) {
                    LogDiagnostic(m_sourceType, "capture", "snapshot.write", "Snapshot failed: " + snapshotPath, imaqGetLastError());
                } else {
                    LogDiagnostic(m_sourceType, "capture", "snapshot.write", "Snapshot saved: " + snapshotPath);
                }
            }

            if (m_isRecording.load()) {
                std::lock_guard<std::mutex> lock(m_recMutex);
                if (!m_aviSession && !m_aviPath.empty() && m_isRecording) {
                    m_aviSession = imaqCreateAVI(m_aviPath.c_str(), NULL, 100, 15, 0);
                    if (!m_aviSession) {
                        LogDiagnostic(m_sourceType, "capture", "recording.open", "AVI create failed: " + m_aviPath, imaqGetLastError());
                    } else {
                        LogDiagnostic(m_sourceType, "capture", "recording.open", "AVI recording started: " + m_aviPath);
                    }
                }
                if (m_aviSession) {
                    const int ok = imaqWriteAVIFrame(img, m_aviSession, NULL, 0);
                    if (!ok) {
                        LogDiagnostic(m_sourceType, "capture", "recording.write", "AVI write failed.", imaqGetLastError());
                    }
                }
            }

            ImageInfo info = {};
            const int infoOk = imaqGetImageInfo(img, &info);
            if (!infoOk) {
                ReturnImage(img);
                const LONG failCount = InterlockedIncrement(&niInfoFailureCount);
                if ((failCount % 25) == 1) {
                    std::ostringstream oss;
                    oss << "imaqGetImageInfo failed. count=" << failCount;
                    LogDiagnostic(m_sourceType, "capture", "ni.imageinfo", oss.str(), imaqGetLastError());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }

            const uint32_t width = static_cast<uint32_t>(info.xRes);
            const uint32_t height = static_cast<uint32_t>(info.yRes);
            const uint32_t stride = static_cast<uint32_t>(info.pixelsPerLine);
            if (!info.imageStart || width == 0 || height == 0 || stride < width) {
                ReturnImage(img);
                const LONG failCount = InterlockedIncrement(&niInfoFailureCount);
                if ((failCount % 25) == 1) {
                    std::ostringstream oss;
                    oss << "Invalid image info. count=" << failCount
                        << " width=" << width
                        << " height=" << height
                        << " stride=" << stride
                        << " imageStart=" << info.imageStart;
                    LogDiagnostic(m_sourceType, "capture", "ni.imageinfo", oss.str());
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            niInfoFailureCount = 0;

            fd.width = width;
            fd.height = height;
            fd.pixels.resize(static_cast<size_t>(width) * height);

            for (uint32_t y = 0; y < height; ++y) {
                const uint8_t* srcRow = reinterpret_cast<const uint8_t*>(info.imageStart) + y * stride;
                uint8_t* dstRow = fd.pixels.data() + static_cast<size_t>(y) * width;
                memcpy(dstRow, srcRow, width);
            }

            ReturnImage(img);
        }

        fd.seqNum = frameID++;

        PollOverlayPackets();
        if (m_previewHWND) {
            DrawPreviewGray(m_previewHWND, fd, GetOverlayStateSnapshot(), IsOverlayPreviewEnabled());
        }

        PushFrame(fd);
    }

    LogDiagnostic(m_sourceType, "capture", "capture.stop", "Capture thread stopped.");
    } catch (const std::exception& ex) {
        LogDiagnostic(m_sourceType, "capture", "capture.exception", std::string("Unhandled exception: ") + ex.what(), m_lastError);
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
        m_poolCond.notify_all();
    } catch (...) {
        LogDiagnostic(m_sourceType, "capture", "capture.exception", "Unhandled unknown exception.", m_lastError);
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
        m_poolCond.notify_all();
    }
}

void ThreadedSender::SendLogic() {
    __try {
        SendLogicImpl();
    }
    __except (LogStructuredException(m_sourceType, "send", "send.seh", GetExceptionCode())) {
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
    }
}

void ThreadedSender::SendLogicImpl() {
    try {
    LogDiagnostic(m_sourceType, "send", "send.start", "Send thread started.");

    std::vector<char> buffer(sizeof(PacketHeader) + UDP_MAX_PAYLOAD);
    std::vector<uint8_t> encodedFrame;

    while (true) {
        FrameData fd;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCond.wait(lock, [this]() { return !m_frameQueue.empty() || !m_running; });
            if (!m_running && m_frameQueue.empty()) {
                break;
            }

            fd = std::move(m_frameQueue.front());
            m_frameQueue.pop();
        }

        if (!m_isSending || fd.pixels.empty() || fd.width == 0 || fd.height == 0) {
            continue;
        }

        const uint8_t* txData = fd.pixels.data();
        uint32_t txSize = static_cast<uint32_t>(fd.pixels.size());
        uint8_t codec = CODEC_RAW_U8;

        if (m_useCompression.load()) {
            EncodeRle(fd.pixels, encodedFrame);
            if (!encodedFrame.empty() && encodedFrame.size() < fd.pixels.size()) {
                txData = encodedFrame.data();
                txSize = static_cast<uint32_t>(encodedFrame.size());
                codec = CODEC_RLE_U8;
            }
        }

        const uint16_t totalChunks = static_cast<uint16_t>((txSize + UDP_MAX_PAYLOAD - 1) / UDP_MAX_PAYLOAD);

        for (uint16_t i = 0; i < totalChunks; ++i) {
            const uint32_t offset = i * UDP_MAX_PAYLOAD;
            const uint32_t currentChunkSize = std::min((uint32_t)UDP_MAX_PAYLOAD, txSize - offset);

            PacketHeader header;
            header.width = static_cast<uint16_t>(fd.width);
            header.height = static_cast<uint16_t>(fd.height);
            header.codec = codec;
            header.reserved0 = 0;
            header.reserved1 = 0;
            header.frameID = fd.seqNum;
            header.chunkIndex = i;
            header.totalChunks = totalChunks;
            header.chunkOffset = offset;
            header.chunkSize = currentChunkSize;

            memcpy(buffer.data(), &header, sizeof(PacketHeader));
            memcpy(buffer.data() + sizeof(PacketHeader), txData + offset, currentChunkSize);

            const int sendResult = sendto(m_udpSocket,
                                          buffer.data(),
                                          static_cast<int>(sizeof(PacketHeader) + currentChunkSize),
                                          0,
                                          reinterpret_cast<struct sockaddr*>(&m_destAddr),
                                          sizeof(m_destAddr));
            if (sendResult == SOCKET_ERROR) {
                const int err = WSAGetLastError();
                static LONG s_sendFailureCount = 0;
                const LONG failCount = InterlockedIncrement(&s_sendFailureCount);
                if ((failCount % 50) == 1) {
                    std::ostringstream oss;
                    oss << "sendto failed. count=" << failCount << " frameID=" << fd.seqNum;
                    LogDiagnostic(m_sourceType, "send", "udp.sendto", oss.str(), err);
                }
            }
        }
    }

    LogDiagnostic(m_sourceType, "send", "send.stop", "Send thread stopped.");
    } catch (const std::exception& ex) {
        LogDiagnostic(m_sourceType, "send", "send.exception", std::string("Unhandled exception: ") + ex.what(), m_lastError);
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
    } catch (...) {
        LogDiagnostic(m_sourceType, "send", "send.exception", "Unhandled unknown exception.", m_lastError);
        m_stopRequested = true;
        m_running = false;
        m_queueCond.notify_all();
    }
}

void ThreadedSender::EncodeRle(const std::vector<uint8_t>& input, std::vector<uint8_t>& output) {
    output.clear();
    if (input.empty()) {
        return;
    }

    output.reserve(input.size() / 2);

    size_t i = 0;
    while (i < input.size()) {
        const uint8_t value = input[i];
        uint8_t run = 1;
        while ((i + run) < input.size() && input[i + run] == value && run < 255) {
            ++run;
        }
        output.push_back(run);
        output.push_back(value);
        i += run;
    }
}
