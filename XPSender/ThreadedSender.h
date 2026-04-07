#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <NIIMAQdx.h>
#include <nivision.h>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <queue>
#include <string>
#include <stdint.h>

struct IGraphBuilder;
struct ICaptureGraphBuilder2;
struct IBaseFilter;
struct IMediaControl;
struct IMediaEventEx;
struct ISampleGrabber;

// Structure for a captured frame
struct FrameData {
    std::vector<uint8_t> pixels;
    uint32_t width;
    uint32_t height;
    uint32_t seqNum;

    FrameData() : width(0), height(0), seqNum(0) {}
};

#pragma pack(push, 1)
struct OverlayPacketHeader {
    char magic[4];
    uint16_t version;
    uint16_t pointCount;
    uint16_t imageWidth;
    uint16_t imageHeight;
    uint32_t frameId;
    uint16_t rotationDegrees;
    uint8_t flags;
    uint8_t reserved[3];
};

struct OverlayPointPacket {
    uint16_t x;
    uint16_t y;
    uint8_t flags;
    uint8_t reserved[3];
};
#pragma pack(pop)

struct OverlayPointState {
    uint16_t x = 0;
    uint16_t y = 0;
    uint8_t flags = 0;
};

struct OverlayRenderState {
    bool enabled = false;
    uint16_t imageWidth = 0;
    uint16_t imageHeight = 0;
    uint16_t rotationDegrees = 0;
    bool flipX = false;
    bool flipY = false;
    uint32_t frameId = 0;
    uint64_t lastUpdateTickMs = 0;
    std::vector<OverlayPointState> points;
};

class ThreadedSender {
public:
    enum class SourceType {
        NI = 0,
        DShow = 1,
        Simulator = 2,
    };

    ThreadedSender(const char* cameraName, const char* targetIP, int targetPort);
    ~ThreadedSender();

    bool Start();
    void Stop();

    void SetPreviewHWND(HWND hwnd) { m_previewHWND = hwnd; }

    // Snapshot and Recording
    void RequestSnapshot(const std::string& path);
    void StartRecording(const std::string& path);
    void StopRecording();
    bool IsRecording() const { return m_isRecording; }

    // Legacy API; keeps NI source behavior.
    void SetCameraName(const char* cameraName) {
        m_cameraName = cameraName;
        m_sourceType = (m_cameraName == "SIMULATOR") ? SourceType::Simulator : SourceType::NI;
        m_sourceDeviceId = m_cameraName;
    }

    void SetSource(SourceType sourceType, const std::string& deviceId) {
        m_sourceType = sourceType;
        m_sourceDeviceId = deviceId;
        m_cameraName = deviceId;
    }

    SourceType GetSourceType() const { return m_sourceType; }
    std::string GetSourceDeviceId() const { return m_sourceDeviceId; }

    void SetTarget(const char* ip, int port) {
        m_targetIP = ip;
        m_targetPort = port;
        m_destAddr.sin_port = htons(m_targetPort);
        m_destAddr.sin_addr.s_addr = inet_addr(m_targetIP.c_str());
    }

    enum class ExposureAutoMode {
        Off = 0,
        Once = 1,
        Continuous = 2,
    };

    bool SetExposure(double exposure);
    bool SetGain(double gain);
    bool GetExposure(double& exposure);
    bool GetGain(double& gain);

    bool SetExposureAuto(ExposureAutoMode mode);
    bool GetExposureAuto(ExposureAutoMode& mode);

    int GetLastErrorCode() const { return m_lastError; }
    void SetSending(bool sending) { m_isSending = sending; }
    bool IsSending() const { return m_isSending; }
    void SetCompressionEnabled(bool enabled) { m_useCompression = enabled; }
    bool IsCompressionEnabled() const { return m_useCompression.load(); }
    void SetOverlayPreviewEnabled(bool enabled) { m_overlayPreviewEnabled = enabled; }
    bool IsOverlayPreviewEnabled() const { return m_overlayPreviewEnabled.load(); }

private:
    void CaptureLogc();
    void SendLogic();
    void CaptureLogicImpl();
    void SendLogicImpl();
    static void EncodeRle(const std::vector<uint8_t>& input, std::vector<uint8_t>& output);

    bool InitDShowCapture();
    void ShutdownDShowCapture();
    bool GrabDShowFrame(FrameData& fd);
    bool TakeSnapshotRequest(std::string& path);
    void PushFrame(FrameData& fd);
    void PollOverlayPackets();
    OverlayRenderState GetOverlayStateSnapshot() const;

    std::string m_cameraName;
    std::string m_sourceDeviceId;
    SourceType m_sourceType = SourceType::NI;
    std::string m_targetIP;
    int m_targetPort;

    bool m_previewEnabled = true;
    std::atomic<bool> m_isSending{false};
    std::atomic<bool> m_useCompression{false};
    std::atomic<bool> m_overlayPreviewEnabled{true};
    bool m_isSimulated = false;

    int m_lastError = 0;
    std::atomic<bool> m_stopRequested{false};

    // Attributes for Basler/NI path only
    double m_exposure = 0.0;
    double m_gain = 0.0;

    std::atomic<bool> m_running;
    HWND m_previewHWND{ NULL };

    // Snapshot and Recording state
    bool m_saveSnapshotRequested = false;
    std::string m_snapshotPath;
    std::mutex m_snapshotMutex;
    std::atomic<bool> m_isRecording{ false };
    std::string m_aviPath;
    AVISession m_aviSession{ 0 };
    std::mutex m_recMutex;

    // Concurrency
    std::thread m_captureThread;
    std::thread m_sendThread;

    std::mutex m_queueMutex;
    std::condition_variable m_queueCond;
    std::queue<FrameData> m_frameQueue;
    static const size_t MAX_FRAME_QUEUE = 4;

    // NI vision session
    IMAQdxSession m_session;

    // Winsock
    SOCKET m_udpSocket;
    SOCKET m_overlaySocket;
    sockaddr_in m_destAddr;
    mutable std::mutex m_overlayMutex;
    OverlayRenderState m_overlayState;

    // NI Image buffer pool
    static const int POOL_SIZE = 5;
    std::vector<Image*> m_imagePool;
    std::queue<Image*> m_freeImages;
    std::mutex m_poolMutex;
    std::condition_variable m_poolCond;

    Image* GetFreeImage();
    void ReturnImage(Image* img);

    // DirectShow capture graph (used only when SourceType::DShow)
    IGraphBuilder* m_graph = nullptr;
    ICaptureGraphBuilder2* m_captureBuilder = nullptr;
    IBaseFilter* m_sourceFilter = nullptr;
    IBaseFilter* m_grabberFilter = nullptr;
    IBaseFilter* m_nullRenderer = nullptr;
    IMediaControl* m_mediaControl = nullptr;
    IMediaEventEx* m_mediaEvent = nullptr;
    ISampleGrabber* m_sampleGrabber = nullptr;
    long m_dshowWidth = 0;
    long m_dshowHeight = 0;
    long m_dshowStride = 0;
    bool m_dshowBottomUp = false;
    GUID m_dshowSubtype;
};
