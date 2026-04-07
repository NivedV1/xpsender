import socket
import struct
import numpy as np
import cv2

# Configuration
UDP_IP = "0.0.0.0" # Listen on all network interfaces
UDP_PORT = 9000
# Removed static width/height
HEADER_FORMAT = "<H H I H H I I"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)

def main():
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((UDP_IP, UDP_PORT))
    
    # Increase socket buffer to handle high throughput
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024 * 5)
    
    print(f"Listening for video stream on UDP port {UDP_PORT}...")

    # Buffer for the current frame
    current_frame_id = -1
    frame_buffer = bytearray()
    chunks_received = 0
    expected_chunks = 0
    current_width = 0
    current_height = 0
    
    while True:
        try:
            # UDP_MAX_PAYLOAD is 1400 in the C++ code + 20 byte header = 1420
            data, addr = sock.recvfrom(2048)
            
            if len(data) < HEADER_SIZE:
                continue
                
            header_bytes = data[:HEADER_SIZE]
            payload = data[HEADER_SIZE:]
            
            width, height, frame_id, chunk_index, total_chunks, chunk_offset, chunk_size = struct.unpack(HEADER_FORMAT, header_bytes)
            
            # If we receive a packet for a NEW frame
            if frame_id != current_frame_id:
                # If we were building an old frame and it was complete, process it
                if chunks_received > 0 and chunks_received == expected_chunks and len(frame_buffer) == current_width * current_height:
                    img_array = np.frombuffer(frame_buffer, dtype=np.uint8).reshape((current_height, current_width))
                    cv2.imshow('XPSender Stream', img_array)
                    if cv2.waitKey(1) & 0xFF == ord('q'):
                        break
                        
                # Start new frame
                current_frame_id = frame_id
                chunks_received = 0
                expected_chunks = total_chunks
                current_width = width
                current_height = height
                
                if len(frame_buffer) != width * height:
                    frame_buffer = bytearray(width * height) 
            
            total_size_expected = current_width * current_height
            if chunk_offset + chunk_size <= total_size_expected and chunk_size == len(payload):
                frame_buffer[chunk_offset:chunk_offset+chunk_size] = payload
                chunks_received += 1
                
        except Exception as e:
            print(f"Error: {e}")

    sock.close()
    cv2.destroyAllWindows()

if __name__ == "__main__":
    main()
