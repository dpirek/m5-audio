# M5StickC Voice Notes

An embedded voice note recorder for the **M5StickC Plus2**. Hold the front **A button** and speak into the built-in microphone. Release it to save the note as a 16 kHz, 16-bit mono WAV file. The screen shows a recording timer, audio level, battery level, and Wi-Fi status.

The device saves notes to its internal flash, so you can record away from Wi-Fi. When it can reach the upload server, it sends the queued notes and removes each local copy after the server confirms it was saved.

## Run the upload server

From the repository root on a computer with Node.js, create a token for a new setup and start the server:

```sh
(umask 077 && openssl rand -hex 32 > .upload-token)
npm start
```

For an existing setup, reuse the existing token. The server listens on port `8080` by default and saves recordings in `recordings/`. To check that it is running, open `http://localhost:8080/health` on the server computer.

## Build and flash the recorder

Install Arduino CLI, the M5Stack ESP32 board package, and the M5Unified library. Create a `.env` file in the repository root:

```dotenv
WIFI_SSID=your-network
WIFI_PASSWORD=your-password
UPLOAD_SERVER_URL=http://192.168.1.10:8080
UPLOAD_TOKEN=your-64-character-hex-token
FQBN=m5stack:esp32:m5stack_stickc_plus2
SERIAL_PORT=/dev/ttyACM0
```

Replace the example IP address with the server computer’s LAN address and use the token from `.upload-token`. Replace the serial port with the one assigned to your device. Keep `.env` out of version control because it contains your Wi-Fi password and upload token.

Connect the M5StickC Plus2 over USB, then build and flash it:

```sh
./scripts/deploy.sh
```

Use `./scripts/build.sh` to build without flashing. The firmware source is in `recorder/VoiceRecorder.ino`, and the upload server is in `server.mjs`.
