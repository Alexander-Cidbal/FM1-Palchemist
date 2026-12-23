#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <WebSocketsServer.h>

#include <ESP32_Host_MIDI.h>
#include <USBConnection.h>
#include <UARTConnection.h>

// Requiere ESP32_Host_MIDI y WebSockets (Links2004).
// El controlador necesita USB OTG como host y alimentacion USB de 5 V.
// El MIDI DIN OUT usa UART1 TX en GPIO13; DIN RX no esta conectado.
const char* WIFI_SSID = "";
const char* WIFI_PASSWORD = "";

constexpr uint16_t HTTP_PORT = 80;
constexpr uint16_t WEBSOCKET_PORT = 81;
constexpr unsigned long STATUS_INTERVAL_MS = 1000;
constexpr int MIDI_DIN_RX_PIN = -1;
constexpr int MIDI_DIN_TX_PIN = 13;

WebServer webServer(HTTP_PORT);
WebSocketsServer webSocket(WEBSOCKET_PORT);
USBConnection usbHost;
UARTConnection dinOut;

int64_t lastSentEventIndex = 0;
int64_t lastForwardedEventIndex = 0;
unsigned long lastStatusBroadcast = 0;
bool usbHostStarted = false;
bool dinOutStarted = false;
bool wasWifiConnected = false;
bool webServicesStarted = false;

const char INDEX_HTML[] PROGMEM = R"HTML(
<!doctype html>
<html lang="es">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Monitor MIDI</title>
  <style>
    :root { color-scheme: dark; font-family: system-ui, sans-serif; }
    body { max-width: 900px; margin: 2rem auto; padding: 0 1rem; background: #10131a; color: #e7eaf0; }
    h1 { margin-bottom: .35rem; }
    .status { display: flex; gap: .6rem; flex-wrap: wrap; margin: 1rem 0; }
    .badge { padding: .35rem .7rem; border-radius: 999px; background: #414652; }
    .ok { background: #155e43; }
    .bad { background: #71383a; }
    #events { list-style: none; padding: 0; }
    #events li { display: grid; grid-template-columns: 6rem 9rem 1fr; gap: .7rem; padding: .6rem .7rem; border-bottom: 1px solid #2b303b; font-family: ui-monospace, monospace; }
    #events li:nth-child(odd) { background: #171b24; }
    .muted { color: #9aa3b2; }
    @media (max-width: 520px) { #events li { grid-template-columns: 4.5rem 1fr; } #events li .detail { grid-column: 1 / -1; } }
  </style>
</head>
<body>
  <h1>Monitor MIDI</h1>
  <p class="muted">Mensajes recibidos por el ESP32-S3 desde USB MIDI.</p>
  <div class="status">
    <span id="wifi" class="badge">Wi-Fi: esperando</span>
    <span id="usb" class="badge">USB MIDI: esperando</span>
    <span id="din" class="badge">MIDI DIN OUT: esperando</span>
    <span id="socket" class="badge">WebSocket: conectando</span>
  </div>
  <ol id="events"></ol>
  <script>
    const wifiBadge = document.getElementById('wifi');
    const usbBadge = document.getElementById('usb');
    const dinBadge = document.getElementById('din');
    const socketBadge = document.getElementById('socket');
    const eventList = document.getElementById('events');
    const MAX_ROWS = 150;

    function setBadge(element, label, connected) {
      element.textContent = label;
      element.className = 'badge ' + (connected ? 'ok' : 'bad');
    }

    function describe(event) {
      switch (event.status) {
        case 'NoteOn': return `${event.note} Note On - velocidad ${event.data2}`;
        case 'NoteOff': return `${event.note} Note Off - velocidad ${event.data2}`;
        case 'PolyPressure': return `${event.note} presion ${event.data2}`;
        case 'ControlChange': return `Controlador ${event.data1} - valor ${event.data2}`;
        case 'ProgramChange': return `Programa ${event.data1}`;
        case 'ChannelPressure': return `Presion de canal ${event.data2}`;
        case 'PitchBend': return `Pitch bend ${event.pitchBend14}`;
        default: return `datos ${event.data1}, ${event.data2}`;
      }
    }

    function addEvent(event) {
      const row = document.createElement('li');
      const time = document.createElement('span');
      const status = document.createElement('span');
      const detail = document.createElement('span');
      time.className = 'muted';
      detail.className = 'detail';
      time.textContent = new Date().toLocaleTimeString();
      status.textContent = `Ch ${event.channel} ${event.status}`;
      detail.textContent = describe(event);
      row.append(time, status, detail);
      eventList.prepend(row);
      while (eventList.children.length > MAX_ROWS) {
        eventList.lastElementChild.remove();
      }
    }

    function connect() {
      const socket = new WebSocket(`ws://${location.hostname}:81/`);
      socket.onopen = () => setBadge(socketBadge, 'WebSocket: conectado', true);
      socket.onclose = () => {
        setBadge(socketBadge, 'WebSocket: reconectando', false);
        setTimeout(connect, 1500);
      };
      socket.onerror = () => socket.close();
      socket.onmessage = (message) => {
        try {
          const event = JSON.parse(message.data);
          if (event.kind === 'status') {
            setBadge(wifiBadge, `Wi-Fi: ${event.wifi ? 'conectado' : 'desconectado'}`, event.wifi);
            const usbText = !event.usbReady
              ? 'error de inicio'
              : event.usbConnected ? 'conectado' : 'esperando dispositivo';
            setBadge(usbBadge, `USB MIDI: ${usbText}`, event.usbReady && event.usbConnected);
            setBadge(
              dinBadge,
              `MIDI DIN OUT: ${event.dinReady ? 'preparada' : 'error de inicio'}`,
              event.dinReady
            );
          } else if (event.kind === 'midi') {
            addEvent(event);
          }
        } catch (error) {
          console.error('Mensaje WebSocket no valido', error);
        }
      };
    }

    connect();
  </script>
</body>
</html>
)HTML";

void sendStatus(uint8_t clientNumber) {
  char payload[128];
  const int length = snprintf(
      payload, sizeof(payload),
      "{\"kind\":\"status\",\"wifi\":%s,\"usbReady\":%s,\"usbConnected\":%s,\"dinReady\":%s}",
      WiFi.status() == WL_CONNECTED ? "true" : "false",
      usbHostStarted ? "true" : "false",
      usbHost.isConnected() ? "true" : "false",
      dinOutStarted ? "true" : "false");

  if (length > 0 && static_cast<size_t>(length) < sizeof(payload)) {
    webSocket.sendTXT(clientNumber, payload, static_cast<size_t>(length));
  }
}

void broadcastStatus() {
  char payload[128];
  const int length = snprintf(
      payload, sizeof(payload),
      "{\"kind\":\"status\",\"wifi\":%s,\"usbReady\":%s,\"usbConnected\":%s,\"dinReady\":%s}",
      WiFi.status() == WL_CONNECTED ? "true" : "false",
      usbHostStarted ? "true" : "false",
      usbHost.isConnected() ? "true" : "false",
      dinOutStarted ? "true" : "false");

  if (length > 0 && static_cast<size_t>(length) < sizeof(payload)) {
    webSocket.broadcastTXT(payload, static_cast<size_t>(length));
  }
}

void onWebSocketEvent(uint8_t clientNumber, WStype_t type, uint8_t* payload, size_t length) {
  (void)payload;
  (void)length;
  if (type == WStype_CONNECTED) {
    sendStatus(clientNumber);
  }
}

int formatMidiEvent(const MIDIEventData& event, char* output, size_t outputSize) {
  char noteName[8] = "";
  switch (event.statusCode) {
    case MIDI_NOTE_OFF:
    case MIDI_NOTE_ON:
    case MIDI_POLY_PRESSURE:
      MIDIHandler::noteWithOctave(event.noteNumber, noteName, sizeof(noteName));
      break;
    default:
      break;
  }

  return snprintf(
      output, outputSize,
      "{\"kind\":\"midi\",\"index\":%lld,\"status\":\"%s\",\"channel\":%u,"
      "\"data1\":%u,\"data2\":%u,\"pitchBend14\":%u,\"note\":\"%s\"}",
      static_cast<long long>(event.index),
      MIDIHandler::statusName(event.statusCode),
      static_cast<unsigned>(event.channel0 + 1),
      static_cast<unsigned>(event.noteNumber),
      static_cast<unsigned>(event.velocity7),
      static_cast<unsigned>(event.pitchBend14),
      noteName);
}

void publishMidiEvents() {
  const auto& events = midiHandler.getQueue();
  for (const MIDIEventData& event : events) {
    if (event.index <= lastSentEventIndex) {
      continue;
    }
    lastSentEventIndex = event.index;

    if (webSocket.connectedClients() == 0) {
      continue;
    }

    char payload[192];
    const int length = formatMidiEvent(event, payload, sizeof(payload));
    if (length > 0 && static_cast<size_t>(length) < sizeof(payload)) {
      webSocket.broadcastTXT(payload, static_cast<size_t>(length));
    } else {
      Serial.println("No se pudo formatear un evento MIDI para WebSocket.");
    }
  }
}

void forwardNotesToDin() {
  const auto& events = midiHandler.getQueue();
  for (const MIDIEventData& event : events) {
    if (event.index <= lastForwardedEventIndex) {
      continue;
    }
    lastForwardedEventIndex = event.index;

    if (!dinOutStarted || event.source != &usbHost) {
      continue;
    }

    const uint8_t channel = static_cast<uint8_t>(event.channel0 + 1);
    bool sent = true;
    switch (event.statusCode) {
      case MIDI_NOTE_ON:
        sent = midiHandler.sendNoteOn(channel, event.noteNumber, event.velocity7, &dinOut);
        break;
      case MIDI_NOTE_OFF:
        sent = midiHandler.sendNoteOff(channel, event.noteNumber, event.velocity7, &dinOut);
        break;
      default:
        break;
    }

    if (!sent) {
      Serial.println("Error: no se pudo reenviar la nota por MIDI DIN.");
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(200);

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  webServer.on("/", HTTP_GET, []() {
    webServer.send_P(200, "text/html; charset=utf-8", INDEX_HTML);
  });
  webServer.onNotFound([]() {
    webServer.send(404, "text/plain; charset=utf-8", "No encontrado");
  });
  webSocket.onEvent(onWebSocketEvent);

  usbHostStarted = usbHost.begin();
  if (usbHostStarted) {
    midiHandler.addTransport(&usbHost);
  } else {
    Serial.print("No se pudo iniciar USB MIDI Host: ");
    Serial.println(usbHost.getLastError());
  }

  dinOutStarted = dinOut.begin(Serial1, MIDI_DIN_RX_PIN, MIDI_DIN_TX_PIN);
  if (dinOutStarted) {
    midiHandler.addTransport(&dinOut);
    Serial.printf("MIDI DIN OUT listo en GPIO%d (UART1, 31250 baudios).\n", MIDI_DIN_TX_PIN);
  } else {
    Serial.println("Error: no se pudo iniciar UART para MIDI DIN OUT.");
  }

  midiHandler.begin();

  Serial.println("Monitor MIDI iniciado.");
  Serial.println("Edita WIFI_SSID y WIFI_PASSWORD antes de cargar el sketch.");
}

void loop() {
  midiHandler.task();

  const bool wifiConnected = WiFi.status() == WL_CONNECTED;
  if (wifiConnected != wasWifiConnected) {
    if (wifiConnected) {
      Serial.print("Monitor web: http://");
      Serial.println(WiFi.localIP());
      if (!webServicesStarted) {
        webServer.begin();
        webSocket.begin();
        webServicesStarted = true;
      }
    } else {
      Serial.println("Wi-Fi desconectado; esperando reconexion.");
    }
    wasWifiConnected = wifiConnected;
  }

  if (webServicesStarted) {
    webServer.handleClient();
    webSocket.loop();
    publishMidiEvents();
  }
  forwardNotesToDin();

  const unsigned long now = millis();
  if (now - lastStatusBroadcast >= STATUS_INTERVAL_MS) {
    lastStatusBroadcast = now;
    if (webServicesStarted && webSocket.connectedClients() > 0) {
      broadcastStatus();
    }
  }
}
