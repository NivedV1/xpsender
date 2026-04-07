#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <NIIMAQdx.h>
#include <nivision.h>
#include <winsock2.h>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <queue>
#include <string>

// Structure for a captured frame
struct FrameData {
    Image* image;
    uint32_t width;
    uint32_t height;
    uint32_t seqNum;

    FrameData() : image(nullptr), width(0), height(0), seqNum(0) {}
};

class ThreadedSender {
public:
    ThreadedSender(const char* cameraName, const char* targetIP, int targetPort);
    ~ThreadedSender();

    bool Start();
    void Stop();

    void SetCameraName(const char* cameraName) { m_cameraName = cameraName; }
    void SetTarget(const char* ip, int port) { 
        m_targetIP = ip; 
        m_targetPort = port; 
        m_destAddr.sin_port = htons(m_targetPort);
        m_destAddr.sin_addr.s_addr = inet_addr(m_targetIP.c_str());
    }

    bool SetExposure(double exposure);
    bool SetGain(double gain);
    bool GetExposure(double& exposure);
    bool GetGain(double& gain);

    int GetLastErrorCode() const { return m_lastError; }
    void SetSending(bool sending) { m_isSending = sending; }
    bool IsSending() const { return m_isSending; }

private:
    void CaptureLogc();
    void SendLogic();

    std::string m_cameraName;
    std::string m_targetIP;
    int m_targetPort;

    bool m_previewEnabled = true;
    std::atomic<bool> m_isSending{false};
    bool m_isSimulated = false;

    int m_lastError = 0;

    // Attributes for Basler
    double m_exposure;
    double m_gain;

    std::atomic<bool> m_running;

    // Concurrency
    std::thread m_captureThread;
    std::thread m_sendThread;

    std::mutex m_queueMutex;
    std::condition_variable m_queueCond;
    std::queue<FrameData> m_frameQueue;

    // NI vision session
    IMAQdxSession m_session;

    // Winsock
    SOCKET m_udpSocket;
    sockaddr_in m_destAddr;

    // NI Image buffer pool
    static const int POOL_SIZE = 5;
    std::vector<Image*> m_imagePool;
    std::queue<Image*> m_freeImages;
    std::mutex m_poolMutex;
    std::condition_variable m_poolCond;

    Image* GetFreeImage();
    void ReturnImage(Image* img);
};
