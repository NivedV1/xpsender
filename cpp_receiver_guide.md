# C++ Receiver Logic for XPSender

Since you already have a custom C++ application, you can receive the video stream directly over the network using standard Windows Sockets (`winsock2`). 

The logic is extremely simple because our C++ sender uses a basic **pixel-chunking protocol** instead of complex H.264 compression. It slices each 640x480 grayscale image into chunks, adds a 16-byte header, and fires them over UDP.

### The Receiver Logic Flow

1. **Bind a Socket**: Open a UDP socket listening on port `9000`.
2. **Receive Packets**: Continuously call `recvfrom()` into a 2048-byte buffer.
3. **Parse Header**: Reinterpret the first 16 bytes as the [PacketHeader](file:///c:/Users/NIVED/Desktop/xp_send/XPSender/ThreadedSender.cpp#13-20) struct.
4. **Copy Chunk**: Copy the remaining payload (the actual pixels) into a large `frameBuffer` array exactly at the position `chunkOffset`.
5. **Frame Complete**: Once you receive all `totalChunks` for a specific `frameID`, the `frameBuffer` now contains a perfect 640x480 RAW grayscale image array! 

Here is exactly how you would write this receiver thread in standard C++:

### Receiver Implementation Example

First, define the exact same header struct used in XPSender:

```cpp
#include <winsock2.h>
#include <vector>
#include <iostream>

#pragma comment(lib, "ws2_32.lib")

#pragma pack(push, 1)
struct PacketHeader {
    uint32_t frameID;
    uint16_t chunkIndex;
    uint16_t totalChunks;
    uint32_t chunkOffset;
    uint32_t chunkSize;
};
#pragma pack(pop)

const int IMAGE_WIDTH = 640;
const int IMAGE_HEIGHT = 480;
const int TOTAL_SIZE = IMAGE_WIDTH * IMAGE_HEIGHT;
```

Next, implement the UDP listening loop. This is typically run inside its own `std::thread`:

```cpp
void UdpReceiverThread() {
    WSADATA wsaData;
    WSAStartup(MAKEWORD(2, 2), &wsaData);

    SOCKET receiveSocket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    
    // Increase receive buffer to handle high framerate bursts
    int rcvbuf = 1024 * 1024 * 5; 
    setsockopt(receiveSocket, SOL_SOCKET, SO_RCVBUF, (const char*)&rcvbuf, sizeof(rcvbuf));

    sockaddr_in recvAddr;
    recvAddr.sin_family = AF_INET;
    recvAddr.sin_port = htons(9000); // The port we listen on
    recvAddr.sin_addr.s_addr = INADDR_ANY;

    bind(receiveSocket, (SOCKADDR*)&recvAddr, sizeof(recvAddr));

    char recvBuffer[2048]; // Max UDP packet size we expect is ~1416
    
    std::vector<uint8_t> frameBuffer(TOTAL_SIZE);
    
    uint32_t currentFrameID = (uint32_t)-1;
    uint16_t chunksReceived = 0;
    uint16_t expectedChunks = 0;

    std::cout << "Listening for video stream on UDP 9000...\n";

    while (true) {
        int bytesReceived = recvfrom(receiveSocket, recvBuffer, sizeof(recvBuffer), 0, nullptr, nullptr);
        
        if (bytesReceived < sizeof(PacketHeader)) continue;

        // Parse the 16-byte header
        PacketHeader* header = reinterpret_cast<PacketHeader*>(recvBuffer);
        
        // If the frame ID changes, we check if we successfully built the previous frame
        if (header->frameID != currentFrameID) {
            if (chunksReceived > 0 && chunksReceived == expectedChunks) {
                
                // ==========================================
                // SUCCESS! frameBuffer now contains the raw 
                // 640x480 grayscale image data!
                // ==========================================
                
                // Example 1: Use it in OpenCV
                // cv::Mat img(IMAGE_HEIGHT, IMAGE_WIDTH, CV_8UC1, frameBuffer.data());
                // cv::imshow("Stream", img);
                // cv::waitKey(1);
                
                // Example 2: Pass it to NI Vision Application
                // imaqArrayToImage(niImage, frameBuffer.data(), IMAGE_WIDTH, IMAGE_HEIGHT);
                
            }
            // Reset for the new frame
            currentFrameID = header->frameID;
            chunksReceived = 0;
            expectedChunks = header->totalChunks;
        }

        // Copy this chunk's pixels into the correct offset inside the main frameBuffer
        int payloadSize = bytesReceived - sizeof(PacketHeader);
        if (header->chunkOffset + payloadSize <= TOTAL_SIZE && payloadSize == header->chunkSize) {
            
            memcpy(frameBuffer.data() + header->chunkOffset, 
                   recvBuffer + sizeof(PacketHeader), 
                   payloadSize);
                   
            chunksReceived++;
        }
    }
}
```

### Wrapping it in OpenCV vs NI Vision
If your existing C++ application uses **OpenCV**, passing the vector data is as simple as constructing a `cv::Mat` utilizing `frameBuffer.data()` directly.
If your C++ app uses **NI Vision**, you can instantiate an empty `IMAQ_IMAGE_U8` and call `imaqArrayToImage(image, frameBuffer.data(), 640, 480)` to map the raw byte array back into natively recognizable NI Hardware formats!
