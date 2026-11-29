# M5 audio recorder

## Deploy to Vercel

1. Import this repository as a Vercel project with the repository root as its Root Directory. Vercel detects `server.ts` as the Node.js entry point.
2. Create a **private** Vercel Blob store and connect it to the project so the deployment has `BLOB_READ_WRITE_TOKEN`.
3. Set `UPLOAD_TOKEN` in the project’s environment to 64 lowercase hex digits. Generate a new token with `openssl rand -hex 32`, or use the same token already configured on the recorder. Keep the Blob token on the server.
4. Deploy and check `https://<project>.vercel.app/health`. Use a deployment URL the recorder can reach without an interactive Vercel login.

The recorder uploads WAVs to `PUT /recordings/<filename>`. Vercel stores accepted recordings in the private store under `recordings/`. On Vercel the server accepts recordings up to 4 MiB, which covers the recorder’s current 0x3F0000-byte storage partition.

## Configure the recorder

Set these values in the repository’s local `.env`:

```dotenv
WIFI_SSID=your-network
WIFI_PASSWORD=your-password
UPLOAD_SERVER_URL=https://your-project.vercel.app
UPLOAD_TOKEN=your-64-character-token
UPLOAD_CA_FILE=/path/to/trusted-root-ca.pem
FQBN=m5stack:esp32:m5stack_stickc_plus2
SERIAL_PORT=/dev/ttyACM0
```

`UPLOAD_CA_FILE` must contain the trusted root CA for the deployment hostname. It can contain multiple PEM certificates to cover multiple valid chains. The recorder synchronizes its clock over NTP before making HTTPS requests. Build with `./scripts/build.sh` or build and flash with `./scripts/deploy.sh`.

For LAN use, `npm start` listens on port 8080 by default, reads `UPLOAD_TOKEN` or the root `.upload-token` file, and saves WAVs to local `recordings/`. The firmware still accepts an HTTP LAN URL without a CA file.
