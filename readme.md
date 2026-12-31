# pix

<img src="images/pix.jpeg" alt="pix" width="150" />

pix is a voice-first AI assistant built for the [Waveshare ESP32-S3 Touch AMOLED 1.8"](https://www.waveshare.com/esp32-s3-touch-amoled-1.8.htm) board

It connects to the Google Gemini Live API over Wi-Fi allowing to talk to it naturally using its built-in microphone and speaker, while an animated pixel face reacts on the AMOLED screen

## What pix can do

- Simple but expressive pixel face UI
- Real-time voice conversations powered by Gemini Live
- Built-in assistant tools: timers, reminders, notes, persistent memory, and notifications
- Google Calendar integration (view, create, and update events)
- Gmail integration (read and manage emails)
- Image generation, editing and gallery
- MicroSD card storage with an SFTP server (`pix.local`) for easy file access

## Setup & Configuration

pix reads its configuration from `/setup/setup.txt` on the microSD card

The file uses simple `KEY=VALUE` lines. Blank lines and lines starting with `#`, `;`, or `//` are ignored, and surrounding quotes around values are automatically trimmed

### Required variables

```ini
SSID=your-wifi-ssid
PASSWORD=your-wifi-password
GEMINI_API_KEY=your-gemini-api-key
GEMINI_LIVE_MODEL=your-gemini-live-model
GEMINI_LIVE_VOICE=your-gemini-live-voice
```

### Optional variables

Add any of these to `/setup/setup.txt` to enable extra features:

- **Time & Timezone:** `TIMEZONE` (used for NTP clock sync and Calendar)
- **Image Generation / Editing:** `GEMINI_IMAGE_MODEL`
- **Gmail:** `GMAIL_EMAIL`, `GMAIL_APP_PASSWORD`
- **Google Calendar:** `GCAL_CLIENT_ID`, `GCAL_CLIENT_SECRET`, `GCAL_REFRESH_TOKEN`, `GCAL_CALENDAR_ID`
- **SFTP Server (`pix.local`):** `SFTP_USERNAME`, `SFTP_PASSWORD`

## How to use pix

After pix boots, it will connect to the Wi-Fi network specified in the configuration file,
when pix displays his white blinking eyes , he is ready.

Press the upper/boot button of the board to start listening, the eyes will turn cyan on connection and 
should quickly become green when it is listening. Than talk and wait for his response.

When done you can press the same button again to stop listening.

If pix displays its angry eyes (red), it means it has lost connection to the Wi-Fi network or some error occurred.

Feel free to ask pix how to use pix itself.

## Origin

pix comes from the [helloesp32](https://github.com/vinceajello/helloesp32) repository and was developed on Google Antigravity with the help of Gemini

### Enjoy pix!
- vince