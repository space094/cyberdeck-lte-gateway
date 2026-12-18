/*
  ============================================================
  LilyGo T-SIM7600G-H — Script basico de validacion
  WiFi + LTE (Entel, Chile) + GPS
  ============================================================

  Objetivo: validar que los tres subsistemas (WiFi del ESP32,
  LTE del SIM7600, y GPS del SIM7600) arrancan y responden.
  Es la base para luego construir la interfaz grafica de status.

  Librerias necesarias (Arduino IDE > Herramientas > Administrar
  bibliotecas):
    - "TinyGSM" de Volodymyr Shymanskyy
    - "TinyGsmClient" viene incluido dentro de la misma libreria

  Placa (Arduino IDE > Herramientas > Placa):
    - Necesitas el paquete "esp32" de Espressif instalado
    - Selecciona: "ESP32 Wrover Module" (el T-SIM7600G-H usa
      un ESP32-WROVER con PSRAM)

  Conexion fisica:
    - Cable al puerto USB-C de PROGRAMACION del ESP32
      (NO al puerto "USB dongle" del modem que usamos para
      las pruebas AT con picocom)
    - Antena LTE en el conector U.FL marcado "MAIN"/"LTE"/"SIM"
    - Antena GPS en el conector U.FL marcado "GPS"/"GNSS"
    - Bateria 18650 puesta (recomendado, evita resets por
      picos de corriente durante la busqueda de red)
    - SIM nano insertada y bien asentada

  Nota IMEI/homologacion: en Chile los equipos con SIM activa
  en red movil deben homologar el IMEI para uso permanente
  (periodo de gracia inicial de fabrica). No es un problema de
  firmware, es un tramite aparte con el operador/organismo
  certificador.
  ============================================================
*/

#define TINY_GSM_MODEM_SIM7600
#define TINY_GSM_RX_BUFFER 1024

#include <WiFi.h>
#include <TinyGsmClient.h>

// ---------- Pines confirmados para T-SIM7600G-H (ESP32, no S3) ----------
// Fuente: utilities.h oficial de LilyGo-Modem-Series, bloque LILYGO_SIM7600X
#define MODEM_RX_PIN        26   // ESP32 RX  <- SIM7600 TX
#define MODEM_TX_PIN        27   // ESP32 TX  -> SIM7600 RX
#define MODEM_DTR_PIN        32   // debe mantenerse LOW para evitar que el modem entre en sleep
#define MODEM_FLIGHT_PIN     25   // control de modo avion (no se toca en este script basico)
#define MODEM_STATUS_PIN     34   // lectura de estado del modem (solo entrada en ESP32)
#define MODEM_RING_PIN       33   // indicador de llamada/SMS entrante (no usado aqui)
#define BOARD_PWRKEY_PIN      4   // pulso de encendido del modem
#define BOARD_LED_PIN         12
#define MODEM_BAUDRATE   115200

#define SerialAT Serial1

// ---------- Credenciales WiFi ----------
const char *WIFI_SSID = "TU_RED_WIFI";
const char *WIFI_PASS = "TU_CLAVE_WIFI";

// ---------- APN Entel Chile ----------
// Confirmado por el IMSI leido en las pruebas AT (730 01 = Entel).
// Si "bam.entelpcs.cl" con usuario/clave en blanco no autentica,
// prueba usuario=entelpcs / clave=entelpcs (variante reportada
// por otros usuarios de SIMs Entel prepago).
const char *APN        = "bam.entelpcs.cl";
const char *GPRS_USER   = "";
const char *GPRS_PASS   = "";

TinyGsm modem(SerialAT);

unsigned long lastStatusPrint = 0;
const unsigned long STATUS_INTERVAL_MS = 15000;

// ------------------------------------------------------------
void powerOnModem() {
  pinMode(BOARD_PWRKEY_PIN, OUTPUT);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);
  delay(100);
  digitalWrite(BOARD_PWRKEY_PIN, HIGH);
  delay(1000);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);
  delay(3000);  // el SIM7600 tarda unos segundos en quedar listo tras el pulso

  // Mantener DTR en LOW para que el modem no entre en modo sleep
  pinMode(MODEM_DTR_PIN, OUTPUT);
  digitalWrite(MODEM_DTR_PIN, LOW);
}

// ------------------------------------------------------------
void connectWiFi() {
  Serial.printf("Conectando a WiFi '%s'...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 15000) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("WiFi conectado, IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("No se pudo conectar al WiFi (continuo igual, WiFi y LTE son independientes).");
  }
}

// ------------------------------------------------------------
bool connectLTE() {
  Serial.println("Inicializando modem...");
  if (!modem.init()) {
    Serial.println("No se pudo inicializar el modem.");
    return false;
  }
  Serial.printf("Modem detectado: %s\n", modem.getModemName().c_str());

  Serial.print("Esperando registro en la red");
  if (!modem.waitForNetwork(180000L, true)) {
    Serial.println(" -> sin registro tras 180s");
    return false;
  }
  Serial.println(" -> registrado");

  Serial.printf("Conectando LTE con APN '%s'...\n", APN);
  if (!modem.gprsConnect(APN, GPRS_USER, GPRS_PASS)) {
    Serial.println("Fallo gprsConnect(). Revisa el APN.");
    return false;
  }
  Serial.println("LTE conectado.");
  return true;
}

// ------------------------------------------------------------
void enableGPS() {
  Serial.println("Activando GPS...");
  modem.enableGPS();
}

// ------------------------------------------------------------
void printStatus() {
  Serial.println("---------------- STATUS ----------------");

  Serial.print("WiFi: ");
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("conectado (%s)\n", WiFi.localIP().toString().c_str());
  } else {
    Serial.println("desconectado");
  }

  Serial.printf("LTE registrado: %s\n", modem.isNetworkConnected() ? "si" : "no");
  Serial.printf("Senal (CSQ): %d\n", modem.getSignalQuality());

  float lat = 0, lon = 0;
  if (modem.getGPS(&lat, &lon)) {
    Serial.printf("GPS fix: lat=%.6f lon=%.6f\n", lat, lon);
  } else {
    Serial.println("GPS: sin fix todavia (puede tardar varios minutos a cielo abierto)");
  }

  Serial.println("-----------------------------------------");
}

// ------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("== LilyGo T-SIM7600G-H - script de validacion ==");

  powerOnModem();
  SerialAT.begin(MODEM_BAUDRATE, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);
  delay(3000);

  connectWiFi();

  if (connectLTE()) {
    enableGPS();
  }
}

void loop() {
  if (millis() - lastStatusPrint > STATUS_INTERVAL_MS) {
    lastStatusPrint = millis();
    printStatus();
  }
}
