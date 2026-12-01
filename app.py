
from flask import Flask, request, jsonify, render_template
from datetime import datetime
import time

app = Flask(__name__)

CONNECTION_TIMEOUT = 5

latest_reading = {
    "raw_adc": 0,
    "status": "Waiting for ESP32...",
    "last_update": "--"
}

last_seen = None
reading_count = 0


@app.route("/")
def index():
    return render_template("index.html")


@app.route("/sensor", methods=["POST"])
def receive_sensor():
    global latest_reading, last_seen, reading_count

    data = request.get_json(silent=True)

    if not data or "raw_adc" not in data:
        return jsonify({"error": "Invalid sensor data"}), 400

    try:
        adc_value = int(data["raw_adc"])
    except (ValueError, TypeError):
        return jsonify({"error": "Invalid ADC value"}), 400

    last_seen = time.monotonic()
    reading_count += 1

    latest_reading = {
        "raw_adc": adc_value,
        "status": "Connected",
        "last_update": datetime.now().strftime("%H:%M:%S")
    }

    print("Received:", latest_reading)

    return jsonify({"message": "Data received"}), 200


@app.route("/data")
def get_data():
    response_data = latest_reading.copy()

    response_data["sequence"] = reading_count

    if last_seen is None:
        response_data["status"] = "Waiting for ESP32..."
    elif time.monotonic() - last_seen > CONNECTION_TIMEOUT:
        response_data["status"] = "Disconnected"
    else:
        response_data["status"] = "Connected"

    return jsonify(response_data)


if __name__ == "__main__":
    app.run(
        host="0.0.0.0",
        port=5000,
        debug=False
    )
