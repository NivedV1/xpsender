package com.example.xpsenderreceiver

import android.graphics.Bitmap
import android.graphics.Color
import android.util.Log
import java.net.DatagramPacket
import java.net.DatagramSocket
import java.nio.ByteBuffer
import java.nio.ByteOrder

class UdpVideoReceiver(private val onFrameReceived: (Bitmap) -> Unit) {

    private val UDP_PORT = 9000
    private val HEADER_SIZE = 20

    private var isRunning = false
    private var receiveThread: Thread? = null

    fun startListening() {
        if (isRunning) return
        isRunning = true
        receiveThread = Thread {
            try {
                val socket = DatagramSocket(UDP_PORT)
                socket.receiveBufferSize = 1024 * 1024 * 5
                
                val buffer = ByteArray(2048)
                val packet = DatagramPacket(buffer, buffer.size)

                var currentFrameId = -1
                var chunksReceived = 0
                var expectedChunks = 0
                var currentWidth = 0
                var currentHeight = 0
                var frameBuffer: ByteArray? = null

                Log.d("UdpVideoReceiver", "Started listening on port $UDP_PORT")

                while (isRunning) {
                    socket.receive(packet)
                    val data = packet.data
                    val length = packet.length

                    if (length < HEADER_SIZE) continue

                    // Parse the 20-byte header (C++ sent this in Little Endian)
                    val byteBuffer = ByteBuffer.wrap(data, 0, HEADER_SIZE)
                    byteBuffer.order(ByteOrder.LITTLE_ENDIAN)

                    val width = byteBuffer.short.toInt() and 0xFFFF
                    val height = byteBuffer.short.toInt() and 0xFFFF
                    val frameId = byteBuffer.int
                    val chunkIndex = byteBuffer.short.toInt() and 0xFFFF
                    val totalChunks = byteBuffer.short.toInt() and 0xFFFF
                    val chunkOffset = byteBuffer.int
                    val chunkSize = byteBuffer.int

                    // If it's a new frame, process the old one
                    if (frameId != currentFrameId) {
                        if (chunksReceived > 0 && chunksReceived == expectedChunks && frameBuffer != null) {
                            // Turn the fully assembled byte array into a Bitmap
                            val bitmap = createGrayscaleBitmap(frameBuffer, currentWidth, currentHeight)
                            // Pass the bitmap back to the UI thread
                            onFrameReceived(bitmap)
                        }

                        currentFrameId = frameId
                        chunksReceived = 0
                        expectedChunks = totalChunks
                        currentWidth = width
                        currentHeight = height
                        
                        val requiredSize = width * height
                        if (frameBuffer == null || frameBuffer.size != requiredSize) {
                            frameBuffer = ByteArray(requiredSize)
                        }
                    }

                    // Copy the payload chunk into the exact memory offset of the image array
                    val payloadSize = length - HEADER_SIZE
                    val totalSizeExpected = currentWidth * currentHeight
                    if (frameBuffer != null && chunkOffset + payloadSize <= totalSizeExpected && payloadSize == chunkSize) {
                        System.arraycopy(data, HEADER_SIZE, frameBuffer, chunkOffset, payloadSize)
                        chunksReceived++
                    }
                }
                socket.close()
            } catch (e: Exception) {
                Log.e("UdpVideoReceiver", "Error receiving UDP", e)
            }
        }
        receiveThread?.start()
    }

    fun stopListening() {
        isRunning = false
        receiveThread?.interrupt()
    }

    // Convert raw 8-bit monochromatic bytes into an Android ARGB_8888 Bitmap
    private fun createGrayscaleBitmap(pixels: ByteArray, width: Int, height: Int): Bitmap {
        val colors = IntArray(width * height)
        for (i in pixels.indices) {
            val grayValue = pixels[i].toInt() and 0xFF
            colors[i] = Color.rgb(grayValue, grayValue, grayValue)
        }
        return Bitmap.createBitmap(colors, width, height, Bitmap.Config.ARGB_8888)
    }
}
