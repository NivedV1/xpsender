# Basler Scout scA640-120fm – Exposure Control via NI IMAQdx

## Overview
This guide explains how to control exposure settings of the Basler Scout camera using NI IMAQdx (LabVIEW).

IMAQdx communicates with the camera using GenICam attributes.

---

## Key Attributes

### 1. Auto Exposure
Attribute:
CameraAttributes::Exposure::ExposureAuto

Values:
- Off
- Once
- Continuous

---

### 2. Manual Exposure Time
Attribute:
CameraAttributes::Exposure::ExposureTimeAbs

Unit:
- Microseconds (µs)

Examples:
- 10000 → 10 ms
- 5000 → 5 ms

---

## Correct Control Sequence

To set manual exposure:

1. Disable auto exposure:
   ExposureAuto = Off

2. Set exposure time:
   ExposureTimeAbs = desired value

---

## Typical IMAQdx Flow

Initialization:
- IMAQdx Open Camera
- IMAQdx Configure Grab

---

### Changing Exposure

If Auto Exposure ON:
- Set ExposureAuto = Continuous

If Auto Exposure OFF:
- Set ExposureAuto = Off
- Set ExposureTimeAbs = user value

---

## Important Notes

### 1. Cannot set exposure when auto is ON
Always disable auto first.

---

### 2. Units are in microseconds
10 ms = 10000 µs

---

### 3. Attribute may not be found
Use:
IMAQdx Enumerate Attributes.vi

Search for:
- Exposure

---

### 4. Some cameras require stopping acquisition
If setting fails:

- IMAQdx Stop Acquisition
- Set attribute
- IMAQdx Start Acquisition

---

### 5. FireWire Cameras (IEEE 1394)
Attributes may appear under:
- AcquisitionControl
- Controls

---

## Exposure vs Frame Rate

| Exposure | Max FPS |
|----------|--------|
| 5 ms     | ~120 fps |
| 10 ms    | ~100 fps |
| 20 ms    | ~50 fps |

---

## Impact on Streaming Pipeline

Exposure affects:
- Frame rate
- Latency
- Network throughput

Ensure:
Camera FPS = Processing Rate = Network Send Rate

---

## Recommended Debug Parameters

Display in UI:
- ExposureTimeAbs
- ExposureAuto
- Actual FPS

---

## Summary

IMAQdx works as a wrapper over GenICam:
- You set attributes
- Camera updates internally
- Output timing changes accordingly

Always:
1. Disable auto exposure first
2. Then set exposure time
