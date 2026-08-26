# Stariver application

This firmware turns the FoloToy AI Passport into a standalone Stariver client.
The device calls `api.stariver.me` directly over certificate-validated HTTPS;
the computer is only needed to build and flash the firmware.

## Features

- Lists completed Ziwei natal reports on the device and lets the user select one.
- Generates and renders the selected report's daily sign.
- Sends free-form questions to Meihua Yishu and Xinghe Luogua.
- Sends free-form questions to the past or future Mirror persona for a selected
  Ziwei natal report.
- Shows server-backed history for Daily Sign, Meihua Yishu, and Xinghe Luogua.
  Meihua and Luogua expose explicit `View history` and `Start again` actions.
  Their large history responses are parsed one record at a time to stay within
  ESP32-C3 memory limits. Mirror intentionally has no history and opens directly
  into report selection.
- Reuses an existing Daily Sign when the same Ziwei report already has one for
  the current China Standard Time date, instead of generating a duplicate.
- Shows the CW2017 state of charge as a numeric percentage in the top-right of
  every main page, refreshed every 30 seconds. Low battery is highlighted and
  an unavailable gauge degrades to `--%`.
- Uses SiliconFlow's `FunAudioLLM/SenseVoiceSmall` transcription model for all
  question input. The ES8311 microphone records 16 kHz/16-bit/mono PCM with a
  default 70/100 input-gain setting. Audio is written to a dedicated temporary
  partition, streamed to the API as WAV, and erased after every attempt. A custom compressed 16 px,
  2 bpp Source Han Sans bitmap font covers CJK Unified, Extension A,
  compatibility, full-width, punctuation and symbol ranges for dynamic results.
- Reassembles large SSE result events on the heap and recursively formats
  stringified/nested Meihua and Luogua result objects as readable Chinese
  sections. Mirror Markdown is reduced to display text, so transport JSON and
  Markdown decoration are never exposed on the device.
- Resumes Stariver SSE responses with `Last-Event-ID` after transient disconnects.

## First boot

When no saved network is available, the Passport starts this setup access point:

- SSID: `AI-Passport-Setup`
- Security: open temporarily during setup (no password)
- Setup page: opens automatically through a captive portal; manual fallback is
  `http://192.168.4.1`

Select a scanned 2.4 GHz Wi-Fi network and enter its password. Hidden networks
can still be entered manually. The setup page requires both a Stariver token
and a SiliconFlow API key; the firmware validates both fields on the page and
again in the HTTP handler before storing them in NVS. The device restarts after
saving. Long-press `DOWN` on the home screen to erase the saved Wi-Fi and
service credentials and return to setup mode.

The captive page includes copyable acquisition URLs and recommends opening
them on a computer so the phone can remain connected to the Passport setup AP:

- Stariver token: open `https://stariver.me/`, sign in, then open the browser
  developer tools and select **Application -> Local Storage ->
  https://stariver.me -> accessToken**. Copy the value without surrounding
  quotes.
- SiliconFlow API key: open
  `https://cloud.siliconflow.cn/account/ak`, sign in, create a key, and copy the
  `sk-` value.

Never send either value to another person. The setup access point and page are
local and temporary but are not end-to-end encrypted, so provision only in a
trusted physical environment.

## Controls

Home, report, and mirror-type pages:

- `UP` / `DOWN`: move selection
- `OK`: select
- long `OK`: return where shown

Daily Sign, Meihua, and Luogua action pages:

- `UP` / `DOWN`: choose history or a new/current reading
- `OK`: open the selected action
- long `OK`: return home

Mirror has no history action page: selecting it on Home goes directly to the
Ziwei report list.

Voice question page:

- `OK`: start recording, then press again to stop and recognize.
- Recognition preview: `OK` submits, `UP` records again, `DOWN` cancels.
- During connection/recording/recognition: `DOWN` cancels safely.
- Luogua checks that the recognized situation contains at least 20 Chinese
  characters before it can be submitted.

Result and daily-sign pages:

- `UP` / `DOWN`: scroll
- `OK`: return home

## Credential storage

The firmware image and source tree contain no service credentials. The setup
portal stores the required Stariver token and SiliconFlow API key in the
`passport` NVS namespace. Secrets are never logged or rendered. The Stariver
token is sent only to `api.stariver.me`, and the SiliconFlow key is sent only as
an HTTPS Bearer credential to `api.siliconflow.cn`.

The ESP32-C3 has no hardware secure element in this repository's confirmed
hardware contract. HTTPS protects credentials after the device joins the
configured network, but a token stored in ordinary NVS can still be recovered by an attacker
with physical flash access. Do not enable irreversible flash-encryption eFuses
without a separate production provisioning plan.

## Voice-input architecture

This build selects exactly one provider adapter: SiliconFlow audio
transcription with `FunAudioLLM/SenseVoiceSmall`. The device records directly to
the `audio_tmp` flash partition, then uses certificate-validated HTTPS multipart
upload to `https://api.siliconflow.cn/v1/audio/transcriptions`. Recording is
limited to 30 seconds and the temporary partition is cleared after success,
failure, or cancellation. Provider JSON is isolated inside the adapter; the UI
only receives final recognized text or a user-readable error.

The open-source tree and community binary contain no credentials. Each user
provisions their own credentials on the setup page; a shared developer key must
never be committed or distributed.

## Validation

Build with ESP-IDF 5.5.3:

```sh
source ../esp-idf-v5.5.3/export.sh
idf.py set-target esp32c3
idf.py build
idf.py -p <USB_SERIAL_JTAG_PORT> flash monitor
```

On-device acceptance requires checking USB startup logs, the numeric battery
percentage, display layout,
three-button navigation, microphone capture and ASR preview, first-boot setup,
report selection, Daily Sign same-day reuse, Meihua/Luogua history, each
Stariver request, SSE reconnect behavior, scrolling, and repeated transitions
without reboot or steadily falling heap.
