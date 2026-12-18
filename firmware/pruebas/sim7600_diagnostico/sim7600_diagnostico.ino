/*
  ============================================================
  LilyGo T-SIM7600G-H — Diagnostico completo de hardware y redes
  ============================================================
  Recorre en orden: ESP32, alimentacion (bateria/solar), WiFi,
  modem+SIM, registro en red LTE, datos GPRS/LTE, y GPS.
  Imprime un informe detallado por seccion y termina con un
  resumen PASS/FAIL. Despues entra en un monitor compacto que
  repite senal/registro/GPS cada 10s, util para ver si aparecen
  cortes por alimentacion durante uso prolongado.

  Libreria necesaria: TinyGSM (de Volodymyr Shymanskyy)
  Placa: ESP32 Wrover Module
  Puerto: el marcado "TTL" en la placa (programacion del ESP32,
  NO el marcado "USB" que usamos para las pruebas AT con picocom)

  IMPORTANTE sobre la lectura de bateria: mientras el USB este
  conectado (como ahora, para ver este monitor), el pin de
  bateria puede reflejar el voltaje de carga en vez del nivel
  real de la bateria. Para una lectura fiel del estado de carga,
  desconecta el USB y alimenta solo por bateria (en ese caso no
  vas a poder ver el Monitor Serie mientras tanto).
  ============================================================
*/

#define TINY_GSM_MODEM_SIM7600
#define TINY_GSM_RX_BUFFER 1024

#include <WiFi.h>
#include <TinyGsmClient.h>

// ---------- Pines confirmados para T-SIM7600G-H (ESP32) ----------
#define MODEM_RX_PIN         26
#define MODEM_TX_PIN         27
#define MODEM_DTR_PIN        32
#define MODEM_FLIGHT_PIN     25
#define MODEM_STATUS_PIN     34
#define MODEM_RING_PIN       33
#define BOARD_PWRKEY_PIN      4
#define BOARD_LED_PIN        12
#define BOARD_BAT_ADC_PIN    35
#define BOARD_SOLAR_ADC_PIN  36
#define MODEM_BAUDRATE   115200

#define SerialAT Serial1

// ---------- Credenciales ----------
const char *WIFI_SSID = "TU_RED_WIFI";
const char *WIFI_PASS = "TU_CLAVE_WIFI";

const char *APN       = "bam.entelpcs.cl";  // Entel Chile, confirmado por IMSI 73001
const char *GPRS_USER = "";
const char *GPRS_PASS = "";

TinyGsm modem(SerialAT);

bool okESP32 = false, okBateria = false, okWiFi = false;
bool okModemAT = false, okSIM = false, okSenal = false;
bool okRegistro = false, okDatos = false, okGPS = false;

// ------------------------------------------------------------
void powerOnModem() {
  pinMode(BOARD_PWRKEY_PIN, OUTPUT);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);
  delay(100);
  digitalWrite(BOARD_PWRKEY_PIN, HIGH);
  delay(1000);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);
  delay(3000);

  pinMode(MODEM_DTR_PIN, OUTPUT);
  digitalWrite(MODEM_DTR_PIN, LOW);  // evita que el modem entre en sleep

  pinMode(MODEM_STATUS_PIN, INPUT);
}

// ------------------------------------------------------------
void seccion(const char *titulo) {
  Serial.println();
  Serial.printf("========== %s ==========\n", titulo);
}

// ------------------------------------------------------------
void testESP32() {
  seccion("ESP32");
  Serial.printf("Chip: %s rev %d, %d nucleos @ %dMHz\n",
                ESP.getChipModel(), ESP.getChipRevision(),
                ESP.getChipCores(), ESP.getCpuFreqMHz());
  Serial.printf("Flash: %.1f MB\n", ESP.getFlashChipSize() / 1048576.0);
  Serial.printf("PSRAM: %s (%.1f MB libres)\n",
                psramFound() ? "presente" : "no detectada",
                ESP.getFreePsram() / 1048576.0);
  Serial.printf("Heap libre: %d KB\n", ESP.getFreeHeap() / 1024);
  okESP32 = true;
}

// ------------------------------------------------------------
void testBateria() {
  seccion("ALIMENTACION");
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  int crudoBat = analogRead(BOARD_BAT_ADC_PIN);
  int crudoSolar = analogRead(BOARD_SOLAR_ADC_PIN);
  float vBat   = analogReadMilliVolts(BOARD_BAT_ADC_PIN) * 2 / 1000.0;
  float vSolar = analogReadMilliVolts(BOARD_SOLAR_ADC_PIN) * 2 / 1000.0;
  Serial.printf("Bateria: crudo=%d -> %.2f V\n", crudoBat, vBat);
  Serial.printf("Solar:   crudo=%d -> %.2f V\n", crudoSolar, vSolar);
  Serial.println("Nota: con USB conectado esta lectura puede reflejar el voltaje");
  Serial.println("de carga, no el nivel real de la bateria.");

  int statusPin = digitalRead(MODEM_STATUS_PIN);
  Serial.printf("MODEM_STATUS_PIN (GPIO34, referencia cruda): %s\n",
                statusPin ? "HIGH" : "LOW");

  okBateria = (vBat > 2.5 && vBat < 4.4);  // rango plausible de LiPo, con margen
}

// ------------------------------------------------------------
void testWiFi() {
  seccion("WIFI");
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("Conectando a '%s'", WIFI_SSID);
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(400);
    Serial.print(".");
  }
  Serial.println();
  okWiFi = (WiFi.status() == WL_CONNECTED);
  if (okWiFi) {
    Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("Gateway: %s\n", WiFi.gatewayIP().toString().c_str());
    Serial.printf("MAC: %s\n", WiFi.macAddress().c_str());
    Serial.printf("RSSI: %d dBm\n", WiFi.RSSI());
  } else {
    Serial.println("No conecto en 15s.");
  }
}

// ------------------------------------------------------------
bool initModemConReintentos() {
  for (int intento = 1; intento <= 5; intento++) {
    Serial.printf("Intento %d de inicializar el modem...\n", intento);
    if (modem.init()) return true;
    Serial.println("  sin respuesta, repulsando PWRKEY...");
    powerOnModem();
  }
  return false;
}

// ------------------------------------------------------------
void testModemYSim() {
  seccion("MODEM Y SIM");
  okModemAT = initModemConReintentos();
  if (!okModemAT) {
    Serial.println("El modem no respondio a AT tras 5 intentos.");
    return;
  }
  Serial.printf("Modelo: %s\n", modem.getModemName().c_str());
  Serial.printf("IMEI: %s\n", modem.getIMEI().c_str());

  SimStatus estadoSim = modem.getSimStatus();
  okSIM = (estadoSim == SIM_READY);
  Serial.printf("Estado SIM: %s\n",
                estadoSim == SIM_READY ? "LISTA" :
                estadoSim == SIM_LOCKED ? "BLOQUEADA (falta PIN)" : "ERROR/NO DETECTADA");
  if (okSIM) {
    Serial.printf("ICCID: %s\n", modem.getSimCCID().c_str());
  }
}

// ------------------------------------------------------------
const char *textoRegistro(bool registrado) {
  return registrado ? "registrado" : "no registrado";
}

// ------------------------------------------------------------
void testRedLTE() {
  seccion("RED LTE");
  if (!okModemAT) {
    Serial.println("Se salta: el modem no respondio en el paso anterior.");
    return;
  }
  int csq = modem.getSignalQuality();
  okSenal = (csq > 0 && csq < 99);
  Serial.printf("CSQ: %d %s\n", csq, okSenal ? "(senal detectada)" : "(sin senal valida)");

  Serial.print("Esperando registro en la red");
  unsigned long start = millis();
  while (!modem.isNetworkConnected() && millis() - start < 180000) {
    delay(2000);
    Serial.print(".");
  }
  Serial.println();
  okRegistro = modem.isNetworkConnected();
  Serial.printf("Estado de registro: %s\n", textoRegistro(okRegistro));

  String op = modem.getOperator();
  Serial.printf("Operador: %s\n", op.length() ? op.c_str() : "(vacio)");
}

// ------------------------------------------------------------
void testDatos() {
  seccion("DATOS (GPRS/LTE)");
  if (!okRegistro) {
    Serial.println("Se salta: no hay registro de red.");
    return;
  }
  Serial.printf("Conectando con APN '%s'...\n", APN);
  okDatos = modem.gprsConnect(APN, GPRS_USER, GPRS_PASS);
  if (okDatos) {
    Serial.printf("Conectado. IP asignada: %s\n", modem.localIP().toString().c_str());
  } else {
    Serial.println("gprsConnect() fallo. Revisa el APN.");
  }
}

// ------------------------------------------------------------
void testGPS() {
  seccion("GPS");
  modem.enableGPS();
  Serial.print("Esperando fix (hasta 45s)");
  float lat = 0, lon = 0;
  unsigned long start = millis();
  while (!okGPS && millis() - start < 45000) {
    okGPS = modem.getGPS(&lat, &lon);
    if (!okGPS) {
      delay(3000);
      Serial.print(".");
    }
  }
  Serial.println();
  if (okGPS) {
    Serial.printf("Fix obtenido: lat=%.6f lon=%.6f\n", lat, lon);
  } else {
    Serial.println("Sin fix todavia (puede necesitar mas tiempo o mejor vista del cielo).");
  }
}

// ------------------------------------------------------------
void imprimirResumen() {
  seccion("RESUMEN");
  Serial.printf("ESP32:            %s\n", okESP32    ? "OK" : "FALLO");
  Serial.printf("Alimentacion:     %s (ver nota de USB arriba)\n", okBateria ? "OK" : "FUERA DE RANGO");
  Serial.printf("WiFi:             %s\n", okWiFi     ? "OK" : "FALLO");
  Serial.printf("Modem (AT):       %s\n", okModemAT  ? "OK" : "FALLO");
  Serial.printf("SIM:              %s\n", okSIM      ? "OK" : "FALLO");
  Serial.printf("Senal (CSQ):      %s\n", okSenal    ? "OK" : "FALLO");
  Serial.printf("Registro LTE:     %s\n", okRegistro ? "OK" : "FALLO");
  Serial.printf("Datos GPRS/LTE:   %s\n", okDatos    ? "OK" : "FALLO");
  Serial.printf("GPS:              %s\n", okGPS      ? "OK" : "SIN FIX (no es necesariamente falla)");
  Serial.println("=====================================");
}

// ------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("== LilyGo T-SIM7600G-H - Diagnostico completo ==");

  powerOnModem();
  SerialAT.begin(MODEM_BAUDRATE, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
  delay(3000);

  testESP32();
  testBateria();
  testWiFi();
  testModemYSim();
  testRedLTE();
  testDatos();
  testGPS();
  imprimirResumen();

  Serial.println();
  Serial.println("Entrando a monitor continuo (cada 10s) para observar estabilidad...");
}

// ------------------------------------------------------------
unsigned long lastLoop = 0;
void loop() {
  if (millis() - lastLoop < 10000) return;
  lastLoop = millis();

  float lat = 0, lon = 0;
  bool fix = modem.getGPS(&lat, &lon);

  Serial.printf("[%lus] WiFi:%s CSQ:%d Reg:%s GPS:%s\n",
                millis() / 1000,
                WiFi.status() == WL_CONNECTED ? "ok" : "caido",
                modem.getSignalQuality(),
                textoRegistro(modem.isNetworkConnected()),
                fix ? String(lat, 5).c_str() : "sin-fix");
}
