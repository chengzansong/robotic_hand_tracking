# Robotic Hand Tracking

Real-time hand and finger joint tracking using OpenCV and MediaPipe, developed as the control interface for an Ecoflex-based pneumatic soft robotic hand.

## Features

- Real-time webcam hand tracking
- Detection and visualization of 21 hand landmarks
- Measurement of finger joint angles
- Normalized finger curl values from 0 to 1

## Installation

1. Clone the repository.
2. Create and activate a Python virtual environment.
3. Install the dependencies:

   ```bash
   pip install -r requirements.txt
   ```

4. Download the MediaPipe Hand Landmarker model:

   ```bash
   curl -L -o hand_landmarker.task https://storage.googleapis.com/mediapipe-models/hand_landmarker/hand_landmarker/float16/1/hand_landmarker.task
   ```

5. Upload the sketch for your mode and run the corresponding Python command below.

## Arduino sketches

Open the sketch for your task in Arduino IDE and select your board and serial port.

- [Live pressure control](arduino/merged_software_controls/merged_software_controls.ino) receives all five finger curvatures from Python over USB at 9600 baud. The Uno reads the enabled HX710B sensors and drives their pumps through the corresponding MOSFETs. Install `HX710AB` version `0.3.1` through the Arduino Library Manager before building. For live control, close the Arduino Serial Monitor and run `python main.py --control --port <serial-port>`, replacing `<serial-port>` with your Arduino's port.
- [Serial echo test](arduino/arduino_test_output/arduino_test_output.ino) echoes the integer curvature from Python at 115200 baud. Run `python main.py --port <serial-port>` with this sketch uploaded and the Arduino Serial Monitor closed.
- [Pressure sensor diagnostics](arduino/Pressure_sensor_test/Pressure_sensor_test.ino) uses the same `HX710AB` library. Run it from the Arduino Serial Monitor at 9600 baud with the line ending set to Newline.

### Five-finger wiring and setup

The wire order and the serial packet order are both thumb, index, middle, ring, pinky.

- HX710B DOUT pins: `A5`, `D7`, `D3`, `A3`, `A1`.
- HX710B SCK pins: `A4`, `D8`, `D2`, `A2`, `A0`.
- MOSFET PWM input pins: `D6`, `D9`, `D5`, `D10`, `D11`.

Live testing currently uses the index, middle, and ring channels selected in `LIVE_TEST_FINGERS`. Keep their chambers open to room air at startup so the sensors can zero. In Serial Monitor at 9600 baud with New Line selected, `z` zeros all enabled channels. While the pumps are disarmed, use `f 1` (thumb), `f 2` (index), `f 3` (middle), `f 4` (ring), or `f 5` (pinky) to choose a sensor for diagnostics and `Z` to zero just that vented sensor. To restore five-finger live control, set `CONTROL_ALL_FINGERS` to `true` and upload again.

Use `c <kPa>` to measure the selected sensor's scale against a reference and `b` for its 3 kPa bench test after calibration. All five entries in `VERIFIED_SENSOR_COUNTS_PER_KPA` currently use `+1000000` counts/kPa. The thumb uses the ring's configured value as a provisional scale. Copy each sensor's measured signed scale into the sketch to keep it across resets. After zeroing or calibrating, the sketch reports the sensor's estimated range and configured cutoff. The estimate uses the vented zero and signed scale, and the channel can arm only when its range exceeds its own cutoff.

In live mode, the Arduino reports `P,finger,target_kPa,measured_kPa,pwm` for armed channels and echoes `F,thumb,index,middle,ring,pinky` in inverse meters when five-finger control is enabled. Each channel maps 0–30 m⁻¹ linearly from 0 kPa to its own software cutoff. Edit the five `*_PRESSURE_CUTOFF_KPA` constants in the sketch to set these limits. The cutoffs are 4.5 kPa for the thumb, 8.5 kPa for the index, middle, and ring fingers, and 9 kPa for the pinky. At full curl, each pump pauses about 0.1 kPa below its cutoff and resumes about 0.2 kPa below it. The pump can stay on below its target while you vent the finger and pressure stays flat or falls, including below the vented baseline. Invalid or missing sensor readings and loss of serial commands disarm all pumps.

## Controls

Press `Q` to close the webcam window.

## Future Development

Calibrate the pressure-to-curvature relationship for each physical finger and evaluate an ESP32-based controller.
