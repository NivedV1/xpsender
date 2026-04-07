# XPSender Dynamic Resolution Protocol (V2)

The `XPSender` custom UDP streaming protocol has been upgraded to properly support dynamic camera resolutions. 

Previously, receivers assumed an uncompressed 640x480 video feed. With the new upgrade, the exact native resolution of the active NI Hardware camera is seamlessly passed directly from the `IMAQdx` driver into the network socket. This allows receivers to dynamically construct perfectly sized memory buffers on the fly.

## What Changed?
The standard 16-byte UDP Payload Header was expanded to **20 Bytes**. The very first four bytes now dictate the width and height of the 8-bit monochromatic frame.

### The New Packet Header Structure (C++ Sender)
```cpp
#pragma pack(push, 1)
struct PacketHeader {
    uint16_t width;        // NEW (+2 bytes)
    uint16_t height;       // NEW (+2 bytes)
    uint32_t frameID;      // (+4)
    uint16_t chunkIndex;   // (+2)
    uint16_t totalChunks;  // (+2)
    uint32_t chunkOffset;  // (+4)
    uint32_t chunkSize;    // (+4)
};
#pragma pack(pop)
```

## How Receivers Unpack the V2 Header

Every time a packet is parsed from UDP `recvfrom()`, the first 20 bytes are extracted:

**1. Python Implementation:**
```python
# Format string upgraded from "<I H H I I" to:
HEADER_FORMAT = "<H H I H H I I"

# Parsing the exact bytes automatically detects dimension changes:
width, height, frame_id, chunk_index, total_chunks, chunk_offset, chunk_size = struct.unpack(HEADER_FORMAT, header_bytes)
```

**2. Android (Kotlin/Java) Implementation:**
```kotlin
// Offset 0-4 are now Width and Height
val width = byteBuffer.short.toInt() and 0xFFFF
val height = byteBuffer.short.toInt() and 0xFFFF
val frameId = byteBuffer.int
```

**3. C++ Standard Receiver Implementation:**
```cpp
// Simply alias the struct pointer
PacketHeader* header = reinterpret_cast<PacketHeader*>(recvBuffer);
uint16_t currentWidth = header->width;
uint16_t currentHeight = header->height;
```

## Receiver Memory Allocation
Because frames can now arrive in arbitrary dimensions (e.g., 656x494, 1920x1080), it is the receiver's responsibility to recreate the continuous pixel byte array linearly in memory:

```cpp
// On New Frame Detected:
int requiredBufferSize = currentWidth * currentHeight;

// Expand or Shrink the memory buffer appropriately:
if (frameBuffer.size() != requiredBufferSize) {
    frameBuffer.resize(requiredBufferSize);
}

// Copy Payload at exact offset
memcpy(frameBuffer.data() + header->chunkOffset, recvBuffer + 20, payloadSize);
```
Once `chunksReceived == totalChunks`, the `frameBuffer` safely contains the full resolution camera image.
