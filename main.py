import argparse
from contextlib import ExitStack
import math
import serial
import cv2
import mediapipe as mp
import numpy as np
import time
from pathlib import Path
from curvature_calculation import finger_curvature

# ---------- Configuration ----------

MODEL_PATH = str(Path(__file__).with_name("hand_landmarker.task"))
ECHO_TIMEOUT_S = 0.25
VISION_UPDATE_S = 0.06
VISION_STARTUP_TIMEOUT_S = 15.0

BaseOptions = mp.tasks.BaseOptions
HandLandmarker = mp.tasks.vision.HandLandmarker
HandLandmarkerOptions = mp.tasks.vision.HandLandmarkerOptions
RunningMode = mp.tasks.vision.RunningMode


# MediaPipe hand skeleton connections
CONNECTIONS = [
    (0, 1), (1, 2), (2, 3), (3, 4),
    (0, 5), (5, 6), (6, 7), (7, 8), 
    (5, 9), (9, 10), (10, 11), (11, 12),
    (9, 13), (13, 14), (14, 15), (15, 16),
    (13, 17), (17, 18), (18, 19), (19, 20),
    (0, 17)
]

# Three landmarks used to calculate one joint angle
JOINTS = {
    "Thumb": (2, 3, 4),
    "Index": (5, 6, 7),
    "Middle": (9, 10, 11),
    "Ring": (13, 14, 15),
    "Pinky": (17, 18, 19)
}

FINGERS = {
    "Thumb": (1, 2, 3, 4),
    "Index": (5, 6, 7, 8),
    "Middle": (9, 10, 11, 12),
    "Ring": (13, 14, 15, 16),
    "Pinky": (17, 18, 19, 20)
}


def joint_angle(a, b, c):
    """
    Compute the angle ABC in degrees.
    a, b, c are 3D landmark coordinates.
    """
    ba = a - b
    bc = c - b

    denominator = np.linalg.norm(ba) * np.linalg.norm(bc)

    if denominator < 1e-8:
        return 180.0

    cosine = np.dot(ba, bc) / denominator
    cosine = np.clip(cosine, -1.0, 1.0)

    return np.degrees(np.arccos(cosine))

def normalize_curl(angle):
    return float(np.clip((180 - angle) / 90, 0, 1))


class IndexCurvatureEcho:
    """Poll Arduino echoes without making the camera wait for a reply."""

    def __init__(self, arduino):
        self.arduino = arduino
        self.pending = None
        self.sent_at = 0.0
        self.partial_reply = b""

    def update(self, curvature):
        available = self.arduino.in_waiting
        if available:
            received = self.partial_reply + self.arduino.read(available)
            replies = received.split(b"\n")
            self.partial_reply = replies.pop()
            if any(reply.rstrip(b"\r") == self.pending for reply in replies):
                print(f"Arduino: {self.pending.decode('ascii')}")
                self.pending = None

        now = time.monotonic()
        if self.pending is not None:
            if now - self.sent_at < ECHO_TIMEOUT_S:
                return
            self.partial_reply = b""

        # Send the current frame's value once the previous exchange is done.
        value = str(int(round(curvature or 0.0))).encode("ascii")
        self.arduino.write(value + b"\n")
        self.pending = value
        self.sent_at = now


class VisionPressureLink:
    """Arm the pressure sketch once and send the latest five finger curvatures."""

    def __init__(self, arduino):
        self.arduino = arduino
        self.state = "waiting"
        self.partial_reply = b""
        self.next_write = 0.0
        self.deadline = time.monotonic() + VISION_STARTUP_TIMEOUT_S

    def update(self, curvatures):
        available = self.arduino.in_waiting
        if available:
            received = self.partial_reply + self.arduino.read(available)
            replies = received.split(b"\n")
            self.partial_reply = replies.pop()
            for reply in replies:
                message = reply.strip().decode("ascii", errors="replace")
                if not message:
                    continue
                print(f"Arduino: {message}")
                if message == "VISION_READY":
                    if self.state == "active":
                        raise RuntimeError("Arduino restarted. Restart live control to arm it again.")
                    if self.state == "waiting":
                        self.state = "ready"
                elif message == "VISION_ARMED" and self.state == "arming":
                    self.state = "active"
                    self.next_write = 0.0
                elif message == "VISION_STOPPED" and self.state != "stopped":
                    self.state = "stopped"
                    print("Pump control stopped. Hand tracking is still running. Restart to re-arm.")
                elif message == "VISION_REJECTED" and self.state != "stopped":
                    raise RuntimeError("Arduino rejected pressure control. See the Arduino messages above.")

        if self.state == "stopped":
            return

        now = time.monotonic()
        if self.state != "active" and now >= self.deadline:
            raise RuntimeError("Arduino did not arm. Check the USB port and the pressure sketch.")
        if self.state == "ready":
            self.arduino.write(b"V\n")
            self.state = "arming"
        elif self.state == "waiting" and now >= self.next_write:
            self.arduino.write(b"?\n")
            self.next_write = now + 0.5
        elif self.state == "active" and now >= self.next_write:
            if curvatures is None or any(
                not math.isfinite(value) or value < 0 for value in curvatures.values()
            ):
                self.arduino.write(b"N\n")
            else:
                values = ",".join(f"{curvatures[finger]:.4g}" for finger in FINGERS)
                self.arduino.write(f"F,{values}\n".encode("ascii"))
            self.next_write = now + VISION_UPDATE_S

    def stop(self):
        try:
            self.arduino.write(b"x\n")
        except serial.SerialException:
            # The Arduino watchdog also stops the pump if USB drops out.
            pass


def draw_hand(frame, landmarks):
    """Draw connections and numbered landmarks."""
    h, w = frame.shape[:2]

    points = [
        (int(lm.x * w), int(lm.y * h))
        for lm in landmarks
    ]

    for start, end in CONNECTIONS:
        cv2.line(
            frame, points[start], points[end],
            (0, 255, 0), 2
        )

    for i, point in enumerate(points):
        cv2.circle(frame, point, 4, (0, 0, 255), -1)
        cv2.putText(
            frame, str(i),
            (point[0] + 5, point[1] - 5),
            cv2.FONT_HERSHEY_SIMPLEX,
            0.4, (255, 255, 255), 1
        )


def main():
    parser = argparse.ArgumentParser(description="Track finger curvature with MediaPipe.")
    parser.add_argument("--port", default="/dev/cu.usbmodem11401", help="Arduino serial port")
    parser.add_argument("--control", action="store_true", help="arm the pressure-control sketch")
    args = parser.parse_args()

    options = HandLandmarkerOptions(
        base_options=BaseOptions(model_asset_path=MODEL_PATH),
        running_mode=RunningMode.VIDEO,
        num_hands=1,
        min_hand_detection_confidence=0.6,
        min_hand_presence_confidence=0.6,
        min_tracking_confidence=0.6
    )

    with ExitStack() as resources:
        arduino = resources.enter_context(serial.Serial(
            args.port,
            baudrate=9600 if args.control else 115200,
            timeout=0,
            write_timeout=0.02,
        ))
        if args.control:
            curvature_link = VisionPressureLink(arduino)
        else:
            time.sleep(2)
            curvature_link = IndexCurvatureEcho(arduino)

        cap = cv2.VideoCapture(0)
        resources.callback(cv2.destroyAllWindows)
        resources.callback(cap.release)
        if not cap.isOpened():
            raise RuntimeError("Cannot open webcam")

        landmarker = resources.enter_context(HandLandmarker.create_from_options(options))
        if args.control:
            resources.callback(curvature_link.stop)
        # MediaPipe VIDEO mode requires increasing timestamps.
        start_time = time.monotonic()
        last_timestamp = -1
        while True:
            success, frame = cap.read()

            if not success:
                break

            # Mirror the image for intuitive movement
            frame = cv2.flip(frame, 1)

            rgb = cv2.cvtColor(frame, cv2.COLOR_BGR2RGB)
            image = mp.Image(
                image_format=mp.ImageFormat.SRGB,
                data=np.ascontiguousarray(rgb)
            )

            timestamp = int(
                (time.monotonic() - start_time) * 1000
            )
            timestamp = max(timestamp, last_timestamp + 1)
            last_timestamp = timestamp

            result = landmarker.detect_for_video(
                image, timestamp
            )

            curvatures = {}
            coords = None
            if result.hand_world_landmarks:
                coords = np.array([
                    [lm.x, lm.y, lm.z] for lm in result.hand_world_landmarks[0]
                ])
            if (
                result.hand_landmarks and coords is not None
                and coords.shape == (21, 3) and np.isfinite(coords).all()
            ):
                landmarks = result.hand_landmarks[0]
                draw_hand(frame, landmarks)

                for i, (finger, (a, b, c)) in enumerate(JOINTS.items()):
                    # Original joint angle calculation
                    angle = joint_angle(coords[a], coords[b], coords[c])
                    # Original normalized curl calculation
                    curl = normalize_curl(angle)

                    # New curvature calculation
                    finger_points = coords[list(FINGERS[finger])]
                    curvature = finger_curvature(finger_points)

                    if finger == "Thumb":
                        curvature *= 1.9
                    curvatures[finger] = curvature

                    # Display joint angle
                    cv2.putText(
                        frame,
                        f"{finger}: {angle:.1f} deg",
                        (20, 35 + i * 30),
                        cv2.FONT_HERSHEY_SIMPLEX,
                        0.7, (255, 255, 0), 2
                    )

                    # Display normalized curl
                    cv2.putText(
                        frame,
                        f"Curl: {curl:.2f}",
                        (260, 35 + i * 30),
                        cv2.FONT_HERSHEY_SIMPLEX,
                        0.7, (0, 255, 255), 2
                    )

                    # Display curvature
                    cv2.putText(
                        frame,
                        f"Curvature: {curvature:.2f} m^-1",
                        (430, 35 + i * 30),
                        cv2.FONT_HERSHEY_SIMPLEX,
                        0.7, (255, 0, 255), 2
                    )
            else:
                cv2.putText(
                    frame, "No hand detected",
                    (20, 35),
                    cv2.FONT_HERSHEY_SIMPLEX,
                    0.8, (0, 0, 255), 2
                )

            if args.control:
                curvature_link.update(curvatures or None)
            else:
                curvature_link.update(curvatures.get("Index"))
            cv2.imshow("Robotic Hand Tracking", frame)

            # Press Q to quit
            if cv2.waitKey(1) & 0xFF == ord("q"):
                break


if __name__ == "__main__":
    main()
