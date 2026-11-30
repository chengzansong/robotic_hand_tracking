int indexCurvature = 0;

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(100);
}

void loop() {
  if (Serial.available() > 0) {
    String message = Serial.readStringUntil('\n');
    message.trim();

    if (message.length() > 0) {
      indexCurvature = message.toInt();

      // Send the same integer back to Python
      Serial.println(indexCurvature);
    }
  }
}