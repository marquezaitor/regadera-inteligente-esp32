#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <DHT.h>

// ================= RED WI-FI PROPIA DEL ESP32 =================
const char* ap_ssid = "Riego_ESP32";
const char* ap_pass = "12345678";

// ================= PINES VERIFICADOS =================
#define PIN_RELAY     26
#define PIN_TRIG      22
#define PIN_ECHO      21
#define PIN_SOIL      34
#define PIN_DHT       4
#define PIN_BUTTON    33
#define PIN_BUZZER    25

// LED RGB 1: Nivel de agua (Cátodo común)
#define PIN_LVL_R     18
#define PIN_LVL_G     19
#define PIN_LVL_B     23

// LED RGB 2: Estado de la bomba (Cátodo común - solo Rojo y Verde)
#define PIN_PUMP_R    17  // TX2
#define PIN_PUMP_G    16  // RX2

// ================= CALIBRACIÓN DE SUELO =================
const int SOIL_DRY_VALUE = 2590; // Valor medido en aire
const int SOIL_WET_VALUE = 1055; // Valor medido en agua

DHT dht(PIN_DHT, DHT11);
WebServer server(80);
Preferences prefs;

// ================= VARIABLES DE CONFIGURACIÓN (SENSOR ELEVADO A 12 CM) =================
float emptyDistCm = 12.0;   // Distancia sensor -> fondo del depósito vacío (cm)
float safeDistCm  = 11.0;   // Distancia máxima segura para arrancar bomba (deja 1.0 cm de agua)
float fullDistCm  = 7.5;    // Distancia sensor -> depósito lleno (4.5 cm de agua hasta cinta negra)
int wateringSeconds = 8;    // Duración de cada riego (segundos)
bool autoMode = false;      // false = Manual | true = Automático
int soilThreshold = 35;     // % de humedad bajo el cual se activa el riego auto

bool pumpRunning = false;
unsigned long pumpStartMillis = 0;
unsigned long lastAutoWaterMillis = 0;
const unsigned long AUTO_COOLDOWN_MS = 600000; // 10 min de espera entre riegos auto

float lastValidDistCm = 9.5; // Conserva la última lectura válida para evitar saltos
float currentDistCm = 9.5;
int waterLevelPct = 0;
int soilMoisturePct = 0;
float temperatureC = 0;
float humidityAir = 0;

unsigned long lastSensorRead = 0;
bool lastButtonState = HIGH;

// ================= CONTROL DE LEDs RGB Y ZUMBADOR =================
void setLevelRGB(bool r, bool g, bool b) {
  digitalWrite(PIN_LVL_R, r ? HIGH : LOW);
  digitalWrite(PIN_LVL_G, g ? HIGH : LOW);
  digitalWrite(PIN_LVL_B, b ? HIGH : LOW);
}

void setPumpRGB(bool r, bool g) {
  digitalWrite(PIN_PUMP_R, r ? HIGH : LOW);
  digitalWrite(PIN_PUMP_G, g ? HIGH : LOW);
}

void beep(int ms) {
  unsigned long end = millis() + ms;
  while (millis() < end) {
    digitalWrite(PIN_BUZZER, HIGH);
    delayMicroseconds(250);
    digitalWrite(PIN_BUZZER, LOW);
    delayMicroseconds(250);
  }
}

// ================= CONTROL DE BOMBA Y SEGURIDAD =================
void setPump(bool state) {
  if (state) {
    if (currentDistCm >= safeDistCm || currentDistCm <= 0) {
      pumpRunning = false;
      digitalWrite(PIN_RELAY, LOW);
      Serial.println("[ALERTA] Riego bloqueado: deposito vacio o nivel bajo.");
      for (int i = 0; i < 3; i++) {
        setPumpRGB(true, false);
        beep(120);
        setPumpRGB(false, false);
        delay(100);
      }
      setPumpRGB(true, false);
      return;
    }

    pumpRunning = true;
    pumpStartMillis = millis();
    digitalWrite(PIN_RELAY, HIGH);
    setPumpRGB(false, true);
    Serial.println("[BOMBA] ENCENDIDA");
  } else {
    pumpRunning = false;
    digitalWrite(PIN_RELAY, LOW);
    setPumpRGB(true, false);
    Serial.println("[BOMBA] APAGADA");
  }
}

// ================= LECTURA DE SENSORES CON FILTRO DE MEDIANA =================
float readUltrasonicCm() {
  float samples[5];
  int valid = 0;

  for (int i = 0; i < 5; i++) {
    digitalWrite(PIN_TRIG, LOW);
    delayMicroseconds(4);
    digitalWrite(PIN_TRIG, HIGH);
    delayMicroseconds(10);
    digitalWrite(PIN_TRIG, LOW);

    long duration = pulseIn(PIN_ECHO, HIGH, 15000);
    if (duration > 0) {
      float d = (duration * 0.0343) / 2.0;
      if (d >= 2.0 && d <= emptyDistCm + 1.5) {
        samples[valid++] = d;
      }
    }
    delay(25);
  }

  if (valid == 0) return lastValidDistCm;

  for (int i = 0; i < valid - 1; i++) {
    for (int j = i + 1; j < valid; j++) {
      if (samples[j] < samples[i]) {
        float tmp = samples[i];
        samples[i] = samples[j];
        samples[j] = tmp;
      }
    }
  }

  float median = samples[valid / 2];
  lastValidDistCm = (lastValidDistCm * 0.4) + (median * 0.6);
  return lastValidDistCm;
}

void updateSensors() {
  currentDistCm = readUltrasonicCm();

  float span = emptyDistCm - fullDistCm;
  if (span <= 0.1) span = 0.1;

  float pct = ((emptyDistCm - currentDistCm) / span) * 100.0;
  waterLevelPct = constrain((int)pct, 0, 100);

  if (currentDistCm >= safeDistCm || waterLevelPct <= 25) {
    setLevelRGB(true, false, false);  // ROJO: Nivel bajo / inseguro
  } else if (waterLevelPct < 65) {
    setLevelRGB(true, true, false);   // AMARILLO: Nivel medio
  } else {
    setLevelRGB(false, true, false);  // VERDE: Nivel alto / lleno
  }

  // Exige 3 lecturas bajas seguidas (6 s) antes de cortar, evitando falsos cortes por oleaje
  static int lowWaterStrikes = 0;
  if (pumpRunning) {
    if (currentDistCm >= safeDistCm) {
      lowWaterStrikes++;
      if (lowWaterStrikes >= 3) {
        Serial.println("[EMERGENCIA] Nivel minimo confirmado durante el riego -> Cortando bomba.");
        lowWaterStrikes = 0;
        setPump(false);
        beep(300);
      }
    } else {
      lowWaterStrikes = 0;
    }
  } else {
    lowWaterStrikes = 0;
  }

  // Lectura múltiple rápida para detectar si se desconecta el sensor de suelo (pin flotante)
  int minRaw = 4095;
  int maxRaw = 0;
  long sumRaw = 0;
  for (int i = 0; i < 10; i++) {
    int val = analogRead(PIN_SOIL);
    if (val < minRaw) minRaw = val;
    if (val > maxRaw) maxRaw = val;
    sumRaw += val;
    delay(2);
  }
  int rawSoil = sumRaw / 10;

  // Si se desconecta el sensor capacitivo, fuerza 0% para probar el modo automático al instante
  bool soilDisconnected = (rawSoil < 750 || rawSoil > 3200 || (maxRaw - minRaw) > 450);

  if (soilDisconnected) {
    soilMoisturePct = 0;
  } else {
    soilMoisturePct = constrain(map(rawSoil, SOIL_DRY_VALUE, SOIL_WET_VALUE, 0, 100), 0, 100);
    if (soilMoisturePct >= soilThreshold + 5) {
      lastAutoWaterMillis = 0; // Rearma el disparo automático al volver a conectarlo en tierra húmeda
    }
  }

  float t = dht.readTemperature();
  float h = dht.readHumidity();
  if (!isnan(t)) temperatureC = t;
  if (!isnan(h)) humidityAir = h;
}

// ================= INTERFAZ WEB HIPERREALISTA (100% OFFLINE) =================
const char INDEX_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="es">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0, user-scalable=no">
<title>Invernadero Inteligente ESP32</title>
<style>
  :root {
    --bg-white: #ffffff;
    --card-bg: rgba(255, 255, 255, 0.78);
    --card-border: rgba(210, 222, 230, 0.85);
    --text-main: #18222c;
    --text-muted: #5c6f7e;
  }

  * { box-sizing: border-box; -webkit-tap-highlight-color: transparent; }

  body {
    margin: 0;
    padding: 0;
    font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
    background: radial-gradient(circle at 50% 32%, #ffffff 0%, #f6f9fb 65%, #eaf0f4 100%);
    color: var(--text-main);
    min-height: 100vh;
    overflow-x: hidden;
  }

  #botanical-backdrop {
    position: fixed;
    inset: 0;
    z-index: 0;
    pointer-events: none;
    display: flex;
    flex-direction: column;
    align-items: center;
    justify-content: center;
    overflow: hidden;
  }

  #rainCanvas {
    position: absolute;
    inset: 0;
    width: 100%;
    height: 100%;
    z-index: 3;
  }

  .plant-wrapper {
    position: relative;
    width: min(86vw, 400px);
    height: min(68vh, 470px);
    margin-top: 25px;
    display: flex;
    align-items: flex-end;
    justify-content: center;
    transform-origin: bottom center;
    transition: transform 0.6s ease;
  }

  .plant-svg {
    width: 100%;
    height: 100%;
    overflow: visible;
    filter: drop-shadow(0 22px 26px rgba(24, 38, 30, 0.14));
  }

  .foliage-group {
    transform-origin: 200px 305px;
    animation: gentleBreeze 6s ease-in-out infinite;
  }

  .raining .foliage-group {
    animation: rainBounce 0.45s ease-in-out infinite alternate;
  }

  .soil-surface {
    transition: fill 1.2s ease;
  }

  .raining .soil-surface {
    fill: #261810;
  }

  @keyframes gentleBreeze {
    0%, 100% { transform: rotate(-1.2deg) scale(1); }
    50% { transform: rotate(1.5deg) scale(1.01); }
  }

  @keyframes rainBounce {
    0% { transform: rotate(-1.6deg) translateY(0px); }
    100% { transform: rotate(1.8deg) translateY(3px); }
  }

  .app-shell {
    position: relative;
    z-index: 2;
    max-width: 520px;
    margin: 0 auto;
    padding: 14px 16px 32px;
    display: flex;
    flex-direction: column;
    min-height: 100vh;
  }

  .top-bar {
    display: flex;
    justify-content: space-between;
    align-items: flex-start;
    gap: 10px;
    margin-bottom: 12px;
  }

  .brand-title { padding-top: 4px; }
  .brand-title h1 {
    margin: 0;
    font-size: 1.15rem;
    font-weight: 800;
    letter-spacing: -0.02em;
    color: #132a1e;
  }

  .brand-sub {
    font-size: 0.78rem;
    color: var(--text-muted);
    display: flex;
    align-items: center;
    gap: 6px;
    margin-top: 3px;
  }

  .live-dot {
    width: 8px;
    height: 8px;
    border-radius: 50%;
    background: #2e7d32;
    box-shadow: 0 0 8px #4caf50;
  }

  .desk-clock {
    background: linear-gradient(180deg, #232323 0%, #0d0d0d 100%);
    border: 2px solid #3a3a3a;
    border-radius: 10px;
    padding: 7px 11px 6px;
    box-shadow:
      0 8px 18px rgba(0, 0, 0, 0.25),
      inset 0 1px 1px rgba(255, 255, 255, 0.2),
      inset 0 -3px 6px rgba(0, 0, 0, 0.8);
    display: flex;
    flex-direction: column;
    align-items: flex-end;
    min-width: 158px;
  }

  .clock-glass {
    background: #090202;
    border: 1px solid #261010;
    border-radius: 5px;
    padding: 4px 7px;
    display: flex;
    align-items: center;
    gap: 2px;
    box-shadow: inset 0 2px 6px rgba(0,0,0,0.95);
  }

  .seg-digit { width: 15px; height: 26px; overflow: visible; }
  .seg-digit-sm { width: 11px; height: 19px; overflow: visible; }
  .seg-on { fill: #ff1e1e; filter: drop-shadow(0 0 3px rgba(255, 30, 30, 0.95)); }
  .seg-off { fill: rgba(255, 30, 30, 0.11); }

  .clock-colon {
    display: flex;
    flex-direction: column;
    justify-content: space-around;
    height: 18px;
    padding: 0 1px;
  }

  .clock-colon span {
    width: 3px;
    height: 3px;
    border-radius: 50%;
    background: #ff1e1e;
    box-shadow: 0 0 4px #ff1e1e;
    transition: opacity 0.15s;
  }

  .clock-footer {
    width: 100%;
    display: flex;
    justify-content: space-between;
    align-items: center;
    margin-top: 4px;
    font-size: 0.62rem;
    letter-spacing: 0.08em;
    color: #9e9e9e;
    font-weight: 700;
  }

  .timer-badge {
    display: none;
    align-items: center;
    gap: 4px;
    color: #ff4444;
    text-shadow: 0 0 6px rgba(255, 40, 40, 0.7);
  }
  .timer-badge.active { display: flex; }

  .glass-card {
    background: var(--card-bg);
    backdrop-filter: blur(10px);
    -webkit-backdrop-filter: blur(10px);
    border: 1px solid var(--card-border);
    border-radius: 16px;
    padding: 12px 14px;
    box-shadow: 0 8px 24px rgba(18, 34, 48, 0.06);
    margin-bottom: 12px;
  }

  .mode-switch {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: 8px;
    background: rgba(232, 239, 244, 0.85);
    padding: 4px;
    border-radius: 12px;
  }

  .mode-btn {
    border: none;
    border-radius: 9px;
    padding: 10px 8px;
    font-size: 0.85rem;
    font-weight: 700;
    cursor: pointer;
    background: transparent;
    color: var(--text-muted);
    transition: all 0.25s ease;
  }

  .mode-btn.active-manual {
    background: #ffffff;
    color: #d84315;
    box-shadow: 0 3px 10px rgba(0, 0, 0, 0.1);
  }

  .mode-btn.active-auto {
    background: #ffffff;
    color: #0277bd;
    box-shadow: 0 3px 10px rgba(0, 0, 0, 0.1);
  }

  .plant-spacer {
    flex: 1;
    min-height: 225px;
    display: flex;
    align-items: flex-end;
    justify-content: center;
    padding-bottom: 10px;
  }

  .status-pill {
    background: rgba(255, 255, 255, 0.88);
    backdrop-filter: blur(8px);
    border: 1px solid rgba(200, 214, 224, 0.9);
    border-radius: 999px;
    padding: 6px 14px;
    font-size: 0.82rem;
    font-weight: 700;
    box-shadow: 0 4px 14px rgba(0, 0, 0, 0.07);
    display: inline-flex;
    align-items: center;
    gap: 7px;
  }

  .metrics-grid {
    display: grid;
    grid-template-columns: repeat(4, 1fr);
    gap: 8px;
    margin-bottom: 12px;
  }

  .metric-box {
    background: var(--card-bg);
    backdrop-filter: blur(10px);
    -webkit-backdrop-filter: blur(10px);
    border: 1px solid var(--card-border);
    border-radius: 14px;
    padding: 10px 6px;
    text-align: center;
    box-shadow: 0 4px 14px rgba(18, 34, 48, 0.05);
  }

  .metric-label {
    font-size: 0.68rem;
    font-weight: 700;
    text-transform: uppercase;
    letter-spacing: 0.03em;
    color: var(--text-muted);
  }

  .metric-val {
    font-size: 1.15rem;
    font-weight: 800;
    margin-top: 3px;
    color: var(--text-main);
  }

  .metric-sub {
    font-size: 0.66rem;
    color: var(--text-muted);
    margin-top: 1px;
  }

  .action-row {
    display: grid;
    grid-template-columns: 1.4fr 1fr;
    gap: 10px;
  }

  .btn-action {
    border: none;
    border-radius: 12px;
    padding: 14px 12px;
    font-size: 0.95rem;
    font-weight: 800;
    cursor: pointer;
    color: #ffffff;
    transition: transform 0.12s ease;
  }

  .btn-action:active { transform: scale(0.97); }
  .btn-rain { background: linear-gradient(135deg, #229954 0%, #146c38 100%); box-shadow: 0 6px 16px rgba(27, 138, 75, 0.3); }
  .btn-stop { background: linear-gradient(135deg, #e53935 0%, #b71c1c 100%); box-shadow: 0 6px 16px rgba(211, 47, 47, 0.25); }

  details.settings-panel summary {
    list-style: none;
    cursor: pointer;
    font-weight: 700;
    font-size: 0.88rem;
    color: var(--text-main);
    display: flex;
    justify-content: space-between;
    align-items: center;
  }
  details.settings-panel summary::-webkit-details-marker { display: none; }

  .form-grid {
    display: grid;
    grid-template-columns: 1fr 1fr;
    gap: 10px;
    margin-top: 12px;
  }

  .field label {
    display: block;
    font-size: 0.74rem;
    font-weight: 600;
    color: var(--text-muted);
    margin-bottom: 4px;
  }

  .field input {
    width: 100%;
    padding: 8px 10px;
    border-radius: 8px;
    border: 1px solid #cbd6df;
    background: #ffffff;
    font-size: 0.9rem;
    color: var(--text-main);
  }

  .btn-save {
    width: 100%;
    margin-top: 12px;
    padding: 11px;
    border: none;
    border-radius: 10px;
    background: #0277bd;
    color: #ffffff;
    font-weight: 700;
    font-size: 0.9rem;
    cursor: pointer;
  }
</style>
</head>
<body>

<div id="botanical-backdrop">
  <canvas id="rainCanvas"></canvas>
  <div class="plant-wrapper" id="plantScene">
    <svg class="plant-svg" viewBox="0 0 400 460" xmlns="http://www.w3.org/2000/svg">
      <defs>
        <linearGradient id="potBody" x1="0%" y1="0%" x2="100%" y2="0%">
          <stop offset="0%" stop-color="#a84a28"/>
          <stop offset="28%" stop-color="#d46b43"/>
          <stop offset="65%" stop-color="#ba5530"/>
          <stop offset="100%" stop-color="#7c3117"/>
        </linearGradient>
        <linearGradient id="potRim" x1="0%" y1="0%" x2="100%" y2="0%">
          <stop offset="0%" stop-color="#b5512d"/>
          <stop offset="30%" stop-color="#e07a52"/>
          <stop offset="70%" stop-color="#c25b36"/>
          <stop offset="100%" stop-color="#833519"/>
        </linearGradient>
        <linearGradient id="leafLight" x1="0%" y1="0%" x2="100%" y2="100%">
          <stop offset="0%" stop-color="#58b868"/>
          <stop offset="55%" stop-color="#2e8b44"/>
          <stop offset="100%" stop-color="#195929"/>
        </linearGradient>
        <linearGradient id="leafDeep" x1="100%" y1="0%" x2="0%" y2="100%">
          <stop offset="0%" stop-color="#3fa152"/>
          <stop offset="60%" stop-color="#226e35"/>
          <stop offset="100%" stop-color="#12421e"/>
        </linearGradient>
        <linearGradient id="leafAccent" x1="20%" y1="0%" x2="80%" y2="100%">
          <stop offset="0%" stop-color="#74cf7e"/>
          <stop offset="50%" stop-color="#399b4d"/>
          <stop offset="100%" stop-color="#1f6630"/>
        </linearGradient>
        <radialGradient id="floorShadow" cx="50%" cy="50%" r="50%">
          <stop offset="0%" stop-color="rgba(20, 32, 26, 0.24)"/>
          <stop offset="70%" stop-color="rgba(20, 32, 26, 0.08)"/>
          <stop offset="100%" stop-color="rgba(20, 32, 26, 0)"/>
        </radialGradient>
      </defs>

      <ellipse cx="200" cy="436" rx="115" ry="16" fill="url(#floorShadow)"/>

      <g class="foliage-group">
        <path d="M200 315 C196 260, 178 215, 145 165" stroke="#265c30" stroke-width="6" fill="none" stroke-linecap="round"/>
        <path d="M200 315 C204 250, 224 205, 260 155" stroke="#22522b" stroke-width="6" fill="none" stroke-linecap="round"/>
        <path d="M200 315 C200 245, 198 180, 202 105" stroke="#2d6b38" stroke-width="6.5" fill="none" stroke-linecap="round"/>
        <path d="M196 275 C170 245, 135 235, 102 225" stroke="#25592e" stroke-width="4.5" fill="none" stroke-linecap="round"/>
        <path d="M205 270 C235 240, 268 230, 302 222" stroke="#25592e" stroke-width="4.5" fill="none" stroke-linecap="round"/>

        <g>
          <path d="M148 172 C102 150, 74 112, 92 78 C114 48, 165 76, 176 135 C178 152, 162 168, 148 172 Z" fill="url(#leafDeep)"/>
          <path d="M148 170 C130 138, 112 108, 94 82" stroke="rgba(180,235,185,0.45)" stroke-width="1.8" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M256 162 C302 142, 330 102, 310 70 C286 42, 236 72, 228 130 C226 146, 240 160, 256 162 Z" fill="url(#leafDeep)"/>
          <path d="M256 160 C274 128, 290 100, 308 74" stroke="rgba(180,235,185,0.42)" stroke-width="1.8" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M202 128 C172 95, 174 42, 203 22 C232 42, 234 95, 202 128 Z" fill="url(#leafAccent)"/>
          <path d="M202 125 L203 28" stroke="rgba(220,255,220,0.55)" stroke-width="2" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M126 232 C84 242, 46 226, 42 196 C40 166, 86 158, 128 196 C138 206, 136 224, 126 232 Z" fill="url(#leafLight)"/>
          <path d="M124 228 C96 218, 70 208, 46 196" stroke="rgba(205,248,210,0.5)" stroke-width="1.7" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M276 230 C318 240, 356 224, 360 194 C362 164, 316 156, 274 194 C264 204, 266 222, 276 230 Z" fill="url(#leafLight)"/>
          <path d="M278 226 C306 216, 332 206, 356 194" stroke="rgba(205,248,210,0.5)" stroke-width="1.7" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M188 220 C142 206, 108 168, 122 132 C138 98, 188 122, 198 182 C201 198, 196 214, 188 220 Z" fill="url(#leafLight)"/>
          <path d="M186 216 C165 188, 144 162, 125 136" stroke="rgba(215,252,218,0.55)" stroke-width="2" fill="none" stroke-linecap="round"/>
        </g>

        <g>
          <path d="M212 226 C258 212, 294 174, 280 136 C264 102, 214 126, 204 188 C201 204, 205 220, 212 226 Z" fill="url(#leafAccent)"/>
          <path d="M214 222 C235 194, 256 168, 277 140" stroke="rgba(220,255,222,0.58)" stroke-width="2" fill="none" stroke-linecap="round"/>
        </g>
      </g>

      <ellipse cx="200" cy="312" rx="76" ry="14" fill="#4a2213"/>
      <ellipse class="soil-surface" cx="200" cy="314" rx="71" ry="11" fill="#4e3423"/>
      <circle cx="176" cy="313" r="2.2" fill="#362216"/>
      <circle cx="195" cy="316" r="2.6" fill="#2d1b11"/>
      <circle cx="218" cy="312" r="2.0" fill="#3a2518"/>
      <circle cx="206" cy="310" r="1.8" fill="#63432e"/>

      <path d="M128 332 L144 426 C146 435, 254 435, 256 426 L272 332 Z" fill="url(#potBody)"/>
      <path d="M128 332 L272 332 L270 341 L130 341 Z" fill="rgba(55, 18, 6, 0.35)"/>
      <rect x="120" y="310" width="160" height="23" rx="7" fill="url(#potRim)"/>
      <path d="M144 313 L144 330" stroke="rgba(255,235,220,0.32)" stroke-width="3" stroke-linecap="round"/>
      <path d="M150 342 L160 422" stroke="rgba(255,235,220,0.18)" stroke-width="4" stroke-linecap="round"/>
    </svg>
  </div>
</div>

<div class="app-shell">
  <div class="top-bar">
    <div class="brand-title">
      <h1>Riego Inteligente</h1>
      <div class="brand-sub">
        <span class="live-dot"></span>
        <span id="connLabel">Conectado · Depósito 12 cm</span>
      </div>
    </div>

    <div class="desk-clock" title="Reloj Digital de Mesa">
      <div class="clock-glass">
        <svg id="dH1" class="seg-digit" viewBox="0 0 36 64"></svg>
        <svg id="dH2" class="seg-digit" viewBox="0 0 36 64"></svg>
        <div class="clock-colon"><span id="col1a"></span><span id="col1b"></span></div>
        <svg id="dM1" class="seg-digit" viewBox="0 0 36 64"></svg>
        <svg id="dM2" class="seg-digit" viewBox="0 0 36 64"></svg>
        <div class="clock-colon"><span id="col2a"></span><span id="col2b"></span></div>
        <svg id="dS1" class="seg-digit" viewBox="0 0 36 64"></svg>
        <svg id="dS2" class="seg-digit" viewBox="0 0 36 64"></svg>
      </div>
      <div class="clock-footer">
        <span>24H LED</span>
        <div class="timer-badge" id="rainTimerBox">
          <span>RIEGO</span>
          <svg id="tR1" class="seg-digit-sm" viewBox="0 0 36 64"></svg>
          <svg id="tR2" class="seg-digit-sm" viewBox="0 0 36 64"></svg>
          <span>S</span>
        </div>
      </div>
    </div>
  </div>

  <div class="glass-card" style="padding: 8px;">
    <div class="mode-switch">
      <button type="button" id="btnManual" class="mode-btn active-manual" onclick="setMode('manual')">MODO MANUAL</button>
      <button type="button" id="btnAuto" class="mode-btn" onclick="setMode('auto')">MODO AUTOMÁTICO</button>
    </div>
  </div>

  <div class="plant-spacer">
    <div class="status-pill" id="pumpStatusPill">
      <span id="statusEmoji">☀️</span>
      <span id="statusText">En espera · Listo para regar</span>
    </div>
  </div>

  <div>
    <div class="metrics-grid">
      <div class="metric-box">
        <div class="metric-label">Depósito</div>
        <div class="metric-val" id="valWater">--%</div>
        <div class="metric-sub" id="valDist">-- cm</div>
      </div>
      <div class="metric-box">
        <div class="metric-label">Suelo</div>
        <div class="metric-val" id="valSoil">--%</div>
        <div class="metric-sub" id="valSoilSub">Humedad</div>
      </div>
      <div class="metric-box">
        <div class="metric-label">Temp.</div>
        <div class="metric-val" id="valTemp">--°</div>
        <div class="metric-sub">Aire</div>
      </div>
      <div class="metric-box">
        <div class="metric-label">Hum. Aire</div>
        <div class="metric-val" id="valAir">--%</div>
        <div class="metric-sub">Ambiente</div>
      </div>
    </div>

    <div class="glass-card">
      <div class="action-row">
        <button type="button" class="btn-action btn-rain" id="btnStart" onclick="sendPump('/start')">REGAR AHORA</button>
        <button type="button" class="btn-action btn-stop" onclick="sendPump('/stop')">DETENER</button>
      </div>
    </div>

    <div class="glass-card">
      <details class="settings-panel" id="cfgDetails">
        <summary>
          <span>Calibración y Parámetros del Sistema</span>
          <span>▾</span>
        </summary>
        <form action="/save" method="GET">
          <div class="form-grid">
            <div class="field">
              <label>Umbral Suelo Auto (%)</label>
              <input type="number" id="inSoil" name="soil" min="5" max="90" value="35">
            </div>
            <div class="field">
              <label>Duración Riego (s)</label>
              <input type="number" id="inTime" name="time" min="1" max="300" value="8">
            </div>
            <div class="field">
              <label>Fondo Vacío (cm)</label>
              <input type="number" step="0.1" id="inEmpty" name="empty" value="12.0">
            </div>
            <div class="field">
              <label>Mínimo Seguro (cm)</label>
              <input type="number" step="0.1" id="inSafe" name="safe" value="11.0">
            </div>
            <div class="field" style="grid-column: span 2;">
              <label>Depósito Lleno (cm)</label>
              <input type="number" step="0.1" id="inFull" name="full" value="7.5">
            </div>
          </div>
          <button type="submit" class="btn-save">Guardar Ajustes en Memoria</button>
        </form>
      </details>
    </div>
  </div>
</div>

<script>
  const SEG_POLYS = [
    "6,3 30,3 26,8 10,8",
    "31,5 34,9 32,29 28,31 26,27 27,9",
    "28,33 32,35 30,55 26,59 24,54 26,36",
    "8,56 24,56 27,61 4,61",
    "5,35 9,33 10,36 8,54 4,58 3,55",
    "7,9 11,5 12,9 10,27 6,31 4,29",
    "8,31 11,28 25,28 27,31 24,34 10,34"
  ];

  const DIGIT_MAP = {
    '0': [1,1,1,1,1,1,0], '1': [0,1,1,0,0,0,0], '2': [1,1,0,1,1,0,1],
    '3': [1,1,1,1,0,0,1], '4': [0,1,1,0,0,1,1], '5': [1,0,1,1,0,1,1],
    '6': [1,0,1,1,1,1,1], '7': [1,1,1,0,0,0,0], '8': [1,1,1,1,1,1,1],
    '9': [1,1,1,1,0,1,1], '-': [0,0,0,0,0,0,1], ' ': [0,0,0,0,0,0,0]
  };

  const initSevenSeg = (svgId) => {
    const svg = document.getElementById(svgId);
    svg.innerHTML = SEG_POLYS.map((pts, i) =>
      `<polygon id="${svgId}_s${i}" points="${pts}" class="seg-off"/>`
    ).join('');
  };

  const setSevenSeg = (svgId, ch) => {
    const mask = DIGIT_MAP[ch] || DIGIT_MAP[' '];
    for (let i = 0; i < 7; i++) {
      const el = document.getElementById(`${svgId}_s${i}`);
      if (el) el.setAttribute('class', mask[i] ? 'seg-on' : 'seg-off');
    }
  };

  ['dH1','dH2','dM1','dM2','dS1','dS2','tR1','tR2'].forEach(initSevenSeg);

  const updateDeskClock = () => {
    const now = new Date();
    const hh = String(now.getHours()).padStart(2, '0');
    const mm = String(now.getMinutes()).padStart(2, '0');
    const ss = String(now.getSeconds()).padStart(2, '0');

    setSevenSeg('dH1', hh[0]); setSevenSeg('dH2', hh[1]);
    setSevenSeg('dM1', mm[0]); setSevenSeg('dM2', mm[1]);
    setSevenSeg('dS1', ss[0]); setSevenSeg('dS2', ss[1]);

    const blink = (now.getMilliseconds() < 500) ? '1' : '0.25';
    ['col1a','col1b','col2a','col2b'].forEach(id => {
      document.getElementById(id).style.opacity = blink;
    });
  };
  setInterval(updateDeskClock, 250);
  updateDeskClock();

  const canvas = document.getElementById('rainCanvas');
  const ctx = canvas.getContext('2d');
  let isRaining = false;
  let drops = [];
  let splashes = [];

  const resizeCanvas = () => {
    canvas.width = window.innerWidth;
    canvas.height = window.innerHeight;
  };
  window.addEventListener('resize', resizeCanvas);
  resizeCanvas();

  const spawnDrop = () => {
    const centerZone = canvas.width * 0.5;
    const spread = Math.min(canvas.width * 0.44, 210);
    return {
      x: centerZone + (Math.random() * 2 - 1) * spread,
      y: -20 - Math.random() * 140,
      len: 14 + Math.random() * 14,
      speed: 9 + Math.random() * 6,
      vx: -1.1 - Math.random() * 0.6,
      alpha: 0.35 + Math.random() * 0.45
    };
  };

  const animateRain = () => {
    ctx.clearRect(0, 0, canvas.width, canvas.height);

    if (isRaining && drops.length < 95) {
      for (let i = 0; i < 4; i++) drops.push(spawnDrop());
    }

    const hitY = canvas.height * 0.56;

    for (let i = drops.length - 1; i >= 0; i--) {
      const d = drops[i];
      d.x += d.vx;
      d.y += d.speed;

      ctx.beginPath();
      const grad = ctx.createLinearGradient(d.x, d.y, d.x + d.vx * 2, d.y + d.len);
      grad.addColorStop(0, 'rgba(33, 150, 243, 0)');
      grad.addColorStop(1, `rgba(2, 136, 209, ${d.alpha})`);
      ctx.strokeStyle = grad;
      ctx.lineWidth = 1.8;
      ctx.lineCap = 'round';
      ctx.moveTo(d.x, d.y);
      ctx.lineTo(d.x + d.vx * 1.5, d.y + d.len);
      ctx.stroke();

      if (d.y > hitY + (Math.random() * 90 - 45)) {
        if (Math.random() < 0.35) {
          splashes.push({ x: d.x, y: d.y, r: 1, maxR: 7 + Math.random() * 5, alpha: 0.6 });
        }
        drops.splice(i, 1);
      }
    }

    for (let i = splashes.length - 1; i >= 0; i--) {
      const s = splashes[i];
      s.r += 0.45;
      s.alpha -= 0.03;
      if (s.alpha <= 0) {
        splashes.splice(i, 1);
        continue;
      }
      ctx.beginPath();
      ctx.ellipse(s.x, s.y, s.r * 1.4, s.r * 0.55, 0, 0, Math.PI * 2);
      ctx.strokeStyle = `rgba(3, 169, 244, ${s.alpha})`;
      ctx.lineWidth = 1.1;
      ctx.stroke();
    }

    requestAnimationFrame(animateRain);
  };
  animateRain();

  let formLoaded = false;

  const applyState = (d) => {
    isRaining = !!d.running;
    const scene = document.getElementById('plantScene');
    if (isRaining) scene.classList.add('raining');
    else scene.classList.remove('raining');

    const btnM = document.getElementById('btnManual');
    const btnA = document.getElementById('btnAuto');
    btnM.className = 'mode-btn' + (!d.auto ? ' active-manual' : '');
    btnA.className = 'mode-btn' + (d.auto ? ' active-auto' : '');

    document.getElementById('valWater').innerText = d.waterPct + '%';
    document.getElementById('valDist').innerText = d.distCm.toFixed(1) + ' cm';
    document.getElementById('valSoil').innerText = d.soilPct + '%';
    document.getElementById('valTemp').innerText = d.temp.toFixed(1) + '°';
    document.getElementById('valAir').innerText = Math.round(d.air) + '%';

    const emojiEl = document.getElementById('statusEmoji');
    const textEl = document.getElementById('statusText');
    const timerBox = document.getElementById('rainTimerBox');

    if (d.running) {
      emojiEl.innerText = '🌧️';
      textEl.innerText = (d.auto ? 'Riego automático activo' : 'Regando planta') + ' (' + d.remSec + ' s)';
      timerBox.classList.add('active');
      const rem = String(Math.min(99, d.remSec)).padStart(2, '0');
      setSevenSeg('tR1', rem[0]);
      setSevenSeg('tR2', rem[1]);
    } else if (d.blocked) {
      emojiEl.innerText = '⚠️';
      textEl.innerText = 'Bloqueado · Depósito bajo (< 1.0 cm)';
      timerBox.classList.remove('active');
    } else {
      emojiEl.innerText = d.auto ? '🌱' : '☀️';
      textEl.innerText = d.auto ? 'Vigilancia automática activa' : 'En espera · Modo manual';
      timerBox.classList.remove('active');
    }

    document.getElementById('btnStart').innerText = 'REGAR AHORA (' + d.duration + 's)';

    if (!formLoaded) {
      document.getElementById('inSoil').value = d.soilThr;
      document.getElementById('inTime').value = d.duration;
      document.getElementById('inEmpty').value = d.emptyCm.toFixed(1);
      document.getElementById('inSafe').value = d.safeCm.toFixed(1);
      document.getElementById('inFull').value = d.fullCm.toFixed(1);
      formLoaded = true;
    }
  };

  const fetchStatus = () => {
    fetch('/status')
      .then(r => r.json())
      .then(applyState)
      .catch(() => {});
  };

  const setMode = (m) => {
    fetch('/mode?set=' + m).then(() => fetchStatus());
  };

  const sendPump = (url) => {
    fetch(url).then(() => fetchStatus());
  };

  setInterval(fetchStatus, 1000);
  fetchStatus();
</script>
</body>
</html>
)rawliteral";

void handleRoot() {
  server.send_P(200, "text/html", INDEX_HTML);
}

void handleStatus() {
  int remSec = 0;
  if (pumpRunning) {
    unsigned long elapsed = millis() - pumpStartMillis;
    unsigned long total = (unsigned long)wateringSeconds * 1000UL;
    remSec = (elapsed < total) ? (int)((total - elapsed + 999) / 1000) : 0;
  }

  bool blocked = (!pumpRunning && (currentDistCm >= safeDistCm || currentDistCm <= 0));

  String json = "{";
  json += "\"auto\":" + String(autoMode ? "true" : "false") + ",";
  json += "\"running\":" + String(pumpRunning ? "true" : "false") + ",";
  json += "\"blocked\":" + String(blocked ? "true" : "false") + ",";
  json += "\"remSec\":" + String(remSec) + ",";
  json += "\"waterPct\":" + String(waterLevelPct) + ",";
  json += "\"distCm\":" + String(currentDistCm, 1) + ",";
  json += "\"soilPct\":" + String(soilMoisturePct) + ",";
  json += "\"temp\":" + String(temperatureC, 1) + ",";
  json += "\"air\":" + String(humidityAir, 0) + ",";
  json += "\"duration\":" + String(wateringSeconds) + ",";
  json += "\"soilThr\":" + String(soilThreshold) + ",";
  json += "\"emptyCm\":" + String(emptyDistCm, 1) + ",";
  json += "\"safeCm\":" + String(safeDistCm, 1) + ",";
  json += "\"fullCm\":" + String(fullDistCm, 1);
  json += "}";
  server.send(200, "application/json", json);
}

void handleStart() {
  setPump(true);
  server.send(200, "text/plain", "OK");
}

void handleStop() {
  setPump(false);
  server.send(200, "text/plain", "OK");
}

void handleMode() {
  if (server.hasArg("set")) {
    String m = server.arg("set");
    if (m == "auto") {
      autoMode = true;
      lastAutoWaterMillis = 0;
      Serial.println("[MODO] Cambiado a AUTOMATICO.");
    } else if (m == "manual") {
      autoMode = false;
      if (pumpRunning) setPump(false);
      Serial.println("[MODO] Cambiado a MANUAL.");
    }
    prefs.putBool("auto", autoMode);
    beep(60);
  }
  server.send(200, "text/plain", "OK");
}

void handleSave() {
  if (server.hasArg("soil"))  soilThreshold = server.arg("soil").toInt();
  if (server.hasArg("time"))  wateringSeconds = server.arg("time").toInt();
  if (server.hasArg("empty")) emptyDistCm = server.arg("empty").toFloat();
  if (server.hasArg("safe"))  safeDistCm = server.arg("safe").toFloat();
  if (server.hasArg("full"))  fullDistCm = server.arg("full").toFloat();

  prefs.putInt("soil", soilThreshold);
  prefs.putInt("time", wateringSeconds);
  prefs.putFloat("empty", emptyDistCm);
  prefs.putFloat("safe", safeDistCm);
  prefs.putFloat("full", fullDistCm);

  lastAutoWaterMillis = 0;

  server.sendHeader("Location", "/");
  server.send(303);
}

// ================= SETUP Y LOOP =================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_RELAY, OUTPUT);
  digitalWrite(PIN_RELAY, LOW);
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(PIN_BUZZER, OUTPUT);

  pinMode(PIN_LVL_R, OUTPUT);
  pinMode(PIN_LVL_G, OUTPUT);
  pinMode(PIN_LVL_B, OUTPUT);
  pinMode(PIN_PUMP_R, OUTPUT);
  pinMode(PIN_PUMP_G, OUTPUT);

  dht.begin();

  prefs.begin("riego4", false);
  autoMode = prefs.getBool("auto", false);
  soilThreshold = prefs.getInt("soil", 35);
  wateringSeconds = prefs.getInt("time", 8);
  emptyDistCm = prefs.getFloat("empty", 12.0);
  safeDistCm = prefs.getFloat("safe", 11.0);
  fullDistCm = prefs.getFloat("full", 7.5);

  setPumpRGB(true, false);

  WiFi.mode(WIFI_AP);
  WiFi.softAP(ap_ssid, ap_pass);

  Serial.println("\n=== RED WI-FI DEL ESP32 ACTIVA ===");
  Serial.println("Red: Riego_ESP32 | Pass: 12345678 | Web: http://192.168.4.1");
  beep(120);

  server.on("/", handleRoot);
  server.on("/status", handleStatus);
  server.on("/mode", handleMode);
  server.on("/start", handleStart);
  server.on("/stop", handleStop);
  server.on("/save", handleSave);
  server.begin();

  updateSensors();
}

void loop() {
  server.handleClient();

  bool btn = digitalRead(PIN_BUTTON);
  if (lastButtonState == HIGH && btn == LOW) {
    delay(50);
    setPump(!pumpRunning);
  }
  lastButtonState = btn;

  if (pumpRunning && (millis() - pumpStartMillis >= (unsigned long)wateringSeconds * 1000UL)) {
    Serial.println("[TEMPORIZADOR] Tiempo de riego completado.");
    setPump(false);
  }

  if (millis() - lastSensorRead >= 2000) {
    lastSensorRead = millis();
    updateSensors();

    if (autoMode && !pumpRunning && soilMoisturePct < soilThreshold) {
      if (millis() - lastAutoWaterMillis >= AUTO_COOLDOWN_MS || lastAutoWaterMillis == 0) {
        Serial.println("[AUTO] Tierra seca detectada -> Iniciando riego automatico.");
        lastAutoWaterMillis = millis();
        setPump(true);
      }
    }
  }
}