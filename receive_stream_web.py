import socket
import struct
import numpy as np
import cv2
import threading
from flask import Flask, Response

# Configuration
UDP_IP = "0.0.0.0"
UDP_PORT = 9000
# Removed static width/height
HEADER_FORMAT = "<H H I H H I I"
HEADER_SIZE = struct.calcsize(HEADER_FORMAT)

app = Flask(__name__)
latest_frame = None
frame_lock = threading.Lock()

def udp_listener():
    global latest_frame
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((UDP_IP, UDP_PORT))
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1024 * 1024 * 5)
    
    current_frame_id = -1
    frame_buffer = bytearray()
    chunks_received = 0
    expected_chunks = 0
    current_width = 0
    current_height = 0
    
    while True:
        try:
            data, addr = sock.recvfrom(2048)
            if len(data) < HEADER_SIZE: continue
                
            header_bytes = data[:HEADER_SIZE]
            payload = data[HEADER_SIZE:]
            width, height, frame_id, chunk_index, total_chunks, chunk_offset, chunk_size = struct.unpack(HEADER_FORMAT, header_bytes)
            
            if frame_id != current_frame_id:
                if chunks_received > 0 and chunks_received == expected_chunks and len(frame_buffer) == current_width * current_height:
                    img_array = np.frombuffer(frame_buffer, dtype=np.uint8).reshape((current_height, current_width))
                    with frame_lock:
                        latest_frame = img_array.copy()
                        
                current_frame_id = frame_id
                chunks_received = 0
                expected_chunks = total_chunks
                current_width = width
                current_height = height
                # Allocate a new buffer for the specific resolution if not already correctly sized
                if len(frame_buffer) != width * height:
                    frame_buffer = bytearray(width * height)
            
            total_size_expected = current_width * current_height
            if chunk_offset + chunk_size <= total_size_expected and chunk_size == len(payload):
                frame_buffer[chunk_offset:chunk_offset+chunk_size] = payload
                chunks_received += 1
                
        except Exception as e:
            pass

def generate_web_feed():
    global latest_frame
    while True:
        with frame_lock:
            if latest_frame is None:
                continue
            # Encode grayscale to JPEG format for web browsers
            ret, jpeg = cv2.imencode('.jpg', latest_frame)
            if not ret: continue
            frame_data = jpeg.tobytes()

        yield (b'--frame\r\n'
               b'Content-Type: image/jpeg\r\n\r\n' + frame_data + b'\r\n')

@app.route('/')
def video_feed():
    # Return a multipart MJPEG response which android web browsers understand natively
    return Response(generate_web_feed(), mimetype='multipart/x-mixed-replace; boundary=frame')

if __name__ == "__main__":
    print("Starting UDP Listener in background...")
    threading.Thread(target=udp_listener, daemon=True).start()
    
    print("Starting Web Server on Port 5000...")
    print("-> To view on your Android Phone, connect to the exact same WiFi network as this PC.")
    print("-> Then, open Google Chrome on your phone and go to: http://<YOUR_PC_IP_ADDRESS>:5000/")
    
    app.run(host='0.0.0.0', port=5000, threaded=True)
