#include "ThreadedSender.h"
#include <iostream>
#include <ws2tcpip.h>
#include <algorithm>
#include <chrono>

#pragma comment(lib, "ws2_32.lib")

#define UDP_MAX_PAYLOAD 1400

// Packet Header
#pragma pack(push, 1)
struct PacketHeader {
    uint16_t width;
    uint16_t height;
    uint32_t frameID;
    uint16_t chunkIndex;
    uint16_t totalChunks;
    uint32_t chunkOffset;
    uint32_t chunkSize;
};
#pragma pack(pop)

ThreadedSender::ThreadedSender(const char* cameraName, const char* targetIP, int targetPort)
    : m_cameraName(cameraName), m_targetIP(targetIP), m_targetPort(targetPort), m_running(false), m_session(0), m_udpSocket(INVALID_SOCKET) {
    
    // Init Winsock
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    m_udpSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (m_udpSocket == INVALID_SOCKET) {
        std::cerr << "Failed to create socket." << std::endl;
    }

    memset(&m_destAddr, 0, sizeof(m_destAddr));
    m_destAddr.sin_family = AF_INET;
    m_destAddr.sin_port = htons(m_targetPort);
    m_destAddr.sin_addr.s_addr = inet_addr(m_targetIP.c_str());

    // Allocate Image Pool
    for (int i = 0; i < POOL_SIZE; ++i) {
        Image* img = imaqCreateImage(IMAQ_IMAGE_U8, 0); // Assuming 8-bit monochrome
        m_imagePool.push_back(img);
        m_freeImages.push(img);
    }
}

ThreadedSender::~ThreadedSender() {
    Stop();

    if (m_udpSocket != INVALID_SOCKET) {
        closesocket(m_udpSocket);
    }
    WSACleanup();

    for (Image* img : m_imagePool) {
        imaqDispose(img);
    }
}

bool ThreadedSender::Start() {
    m_lastError = 0;
    
    if (m_cameraName == "SIMULATOR") {
        m_isSimulated = true;
        m_running = true;
        m_captureThread = std::thread(&ThreadedSender::CaptureLogc, this);
        m_sendThread = std::thread(&ThreadedSender::SendLogic, this);
        std::cout << "ThreadedSender (SIMULATOR) started." << std::endl;
        return true;
    }
    m_isSimulated = false;

    int status = IMAQdxOpenCamera(m_cameraName.c_str(), IMAQdxCameraControlModeController, &m_session);
    if (status != 0) {
        m_lastError = status;
        std::cerr << "Camera open failed: " << m_cameraName << ", error " << status << "\n";
        return false;
    }

    status = IMAQdxConfigureGrab(m_session);
    if (status != 0) {
        m_lastError = status;
        std::cerr << "Configure grab failed\n";
        IMAQdxCloseCamera(m_session);
        return false;
    }

    status = IMAQdxStartAcquisition(m_session);
    if (status != 0) {
        m_lastError = status;
        std::cerr << "Start acquisition failed\n";
        IMAQdxCloseCamera(m_session);
        return false;
    }

    m_running = true;
    m_captureThread = std::thread(&ThreadedSender::CaptureLogc, this);
    m_sendThread = std::thread(&ThreadedSender::SendLogic, this);

    std::cout << "ThreadedSender started." << std::endl;
    return true;
}

void ThreadedSender::Stop() {
    if (!m_running) return;
    
    m_running = false;
    m_queueCond.notify_all();
    m_poolCond.notify_all();

    // Abort the hardware acquisition immediately
    if (!m_isSimulated && m_session != 0) {
        IMAQdxStopAcquisition(m_session);
    }

    // We must manually pump Windows messages while waiting for the capture thread to end,
    // otherwise imaqDisplayImage() in the capture thread will deadlock against us!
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

    if (!m_isSimulated && m_session != 0) {
        IMAQdxCloseCamera(m_session);
        m_session = 0;
    }
    std::cout << "ThreadedSender stopped." << std::endl;
}

bool ThreadedSender::SetExposure(double exposure) {
    if (m_isSimulated || m_session == 0) return false;
    int status = IMAQdxSetAttribute(m_session, "ExposureTimeAbs", IMAQdxValueTypeF64, exposure);
    if (status != 0) {
        long long expRaw = (long long)exposure;
        status = IMAQdxSetAttribute(m_session, "ExposureTimeRaw", IMAQdxValueTypeI64, expRaw);
    }
    return (status == 0);
}

bool ThreadedSender::GetExposure(double& exposure) {
    if (m_session == 0) return false;
    int status = IMAQdxGetAttribute(m_session, "ExposureTimeAbs", IMAQdxValueTypeF64, &exposure);
    if (status != 0) {
        long long expRaw;
        status = IMAQdxGetAttribute(m_session, "ExposureTimeRaw", IMAQdxValueTypeI64, &expRaw);
        if (status == 0) exposure = (double)expRaw;
    }
    return (status == 0);
}

bool ThreadedSender::SetGain(double gain) {
    if (m_session == 0) return false;
    int status = IMAQdxSetAttribute(m_session, "Gain", IMAQdxValueTypeF64, gain);
    if (status != 0) {
        long long gainRaw = (long long)gain;
        status = IMAQdxSetAttribute(m_session, "GainRaw", IMAQdxValueTypeI64, gainRaw);
    }
    return (status == 0);
}

bool ThreadedSender::GetGain(double& gain) {
    if (m_session == 0) return false;
    int status = IMAQdxGetAttribute(m_session, "Gain", IMAQdxValueTypeF64, &gain);
    if (status != 0) {
        long long gainRaw;
        status = IMAQdxGetAttribute(m_session, "GainRaw", IMAQdxValueTypeI64, &gainRaw);
        if (status == 0) gain = (double)gainRaw;
    }
    return (status == 0);
}

Image* ThreadedSender::GetFreeImage() {
    std::unique_lock<std::mutex> lock(m_poolMutex);
    m_poolCond.wait(lock, [this]() { return !m_freeImages.empty() || !m_running; });
    if (!m_running && m_freeImages.empty()) return nullptr;
    
    Image* img = m_freeImages.front();
    m_freeImages.pop();
    return img;
}

void ThreadedSender::ReturnImage(Image* img) {
    std::unique_lock<std::mutex> lock(m_poolMutex);
    m_freeImages.push(img);
    m_poolCond.notify_one();
}

void ThreadedSender::CaptureLogc() {
    uint32_t frameID = 0;
    while (m_running) {
        Image* img = GetFreeImage();
        if (!img) break;

        int width = 0, height = 0;

        if (m_isSimulated) {
            imaqSetImageSize(img, 640, 480);
            width = 640;
            height = 480;
            
            ImageInfo info;
            imaqGetImageInfo(img, &info);
            uint8_t* pData = (uint8_t*)info.imageStart;
            memset(pData, 50, 640 * 480); // Dark gray background
            
            int row = (frameID * 5) % 480;
            int wipeHeight = std::min(20, 480 - row);
            for (int r = 0; r < wipeHeight; ++r) {
                memset(pData + (row + r) * info.pixelsPerLine, 255, 640);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(33)); // ~30 fps
        } else {
            uInt32 actualBufferNumber;
            int status = IMAQdxGrab(m_session, img, 1, &actualBufferNumber);
            if (status != 0) {
                std::cerr << "Grab failed! Status: " << status << std::endl;
                ReturnImage(img);
                continue;
            }
            imaqGetImageSize(img, &width, &height);
        }

        if (m_previewEnabled) {
            imaqDisplayImage(img, 0, TRUE);
        }

        FrameData fd;
        fd.image = img;
        fd.width = width;
        fd.height = height;
        fd.seqNum = frameID++;

        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_frameQueue.push(fd);
        }
        m_queueCond.notify_one();
    }
}

void ThreadedSender::SendLogic() {
    std::vector<char> buffer(sizeof(PacketHeader) + UDP_MAX_PAYLOAD);

    while (m_running) {
        FrameData fd;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCond.wait(lock, [this]() { return !m_frameQueue.empty() || !m_running; });
            if (!m_running && m_frameQueue.empty()) break;

            fd = m_frameQueue.front();
            m_frameQueue.pop();
        }

        ImageInfo info;
        imaqGetImageInfo(fd.image, &info);
        
        if (m_isSending) {
            uint8_t* pData = (uint8_t*)info.imageStart;
            uint32_t totalSize = info.xRes * info.yRes; // Assuming 8-bit image

            // Calculate chunks
            uint16_t totalChunks = (uint16_t)((totalSize + UDP_MAX_PAYLOAD - 1) / UDP_MAX_PAYLOAD);

            for (uint16_t i = 0; i < totalChunks; ++i) {
                uint32_t offset = i * UDP_MAX_PAYLOAD;
                uint32_t currentChunkSize = std::min((uint32_t)UDP_MAX_PAYLOAD, totalSize - offset);

                PacketHeader header;
                header.width = (uint16_t)info.xRes;
                header.height = (uint16_t)info.yRes;
                header.frameID = fd.seqNum;
                header.chunkIndex = i;
                header.totalChunks = totalChunks;
                header.chunkOffset = offset;
                header.chunkSize = currentChunkSize;

                memcpy(buffer.data(), &header, sizeof(PacketHeader));
                memcpy(buffer.data() + sizeof(PacketHeader), pData + offset, currentChunkSize);

                sendto(m_udpSocket, buffer.data(), sizeof(PacketHeader) + currentChunkSize, 0, (struct sockaddr*)&m_destAddr, sizeof(m_destAddr));
            }
        }

        ReturnImage(fd.image);
    }
}
