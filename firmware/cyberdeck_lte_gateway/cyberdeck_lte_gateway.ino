/*
  ============================================================
  LilyGo T-SIM7600G-H — Diagnostico + Servidor WiFi (sin USB)
  ============================================================
  Basado en las pruebas documentadas en Drive (Fase 1) y el
  manual tecnico del proyecto. Incorpora dos pines que faltaban
  en las pruebas anteriores:

    MODEM_POWER_ON (GPIO23) — habilita la alimentacion del SIM7600
    MODEM_RST      (GPIO5)  — reset hardware del modem

  Segun el manual del proyecto, sin llevar POWER_ON a HIGH el
  modem puede quedar con el riel de alimentacion sin habilitar
  correctamente — candidato directo a los resets/fallos AT
  intermitentes vistos en las pruebas anteriores.

  Para la conexion de datos se usa AT directo (CGDCONT + NETOPEN
  + IPADDR) en vez de TinyGSM: el resumen de pruebas en Drive
  registra que TinyGSM reportaba fallo de GPRS aunque NETOPEN
  indicaba apertura exitosa.

  El ESP32 arranca como Access Point WiFi ("CyberdeckLTE") con
  un servidor HTTP en el puerto 8080. Conecta tu PC/telefono a
  esa red y visita http://192.168.4.1:8080/status — asi puedes
  desconectar el cable USB por completo y ver el estado con el
  LilyGo alimentado solo por bateria.

  Librerias necesarias (Arduino IDE / arduino-cli):
    - ArduinoJson (v6.x, de Benoit Blanchon)
  (WiFi.h y WebServer.h ya vienen con el core esp32)
  ============================================================
*/

#include <WiFi.h>
#include <WebServer.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <ArduinoOTA.h>

// ---------- Pines LilyGO T-SIM7600G-H (segun manual del proyecto) ----------
#define MODEM_PWRKEY       4
#define MODEM_RST          5
#define MODEM_POWER_ON    23
#define MODEM_TX          27
#define MODEM_RX          26
#define BOARD_BAT_ADC_PIN 35
#define BOARD_SOLAR_ADC_PIN 36

#define SerialMon Serial      // USB, opcional — solo para depuracion inicial
#define SerialAT  Serial1     // ESP32 <-> SIM7600

// ---------- Access Point local (para desconectar el USB) ----------
const char *AP_SSID = "CyberdeckLTE";
const char *AP_PASS = "CAMBIAR_CLAVE_AP";   // minimo 8 caracteres

// ---------- Red de casa (AP+STA: el ESP32 se une TAMBIEN a esta red,
// asi la Pi lo alcanza sin desconectarse de su red normal / Tailscale) ----------
const char *HOME_SSID = "TU_RED_WIFI";
const char *HOME_PASS = "TU_CLAVE_WIFI";
const char *MDNS_HOST = "cyberdeck-lte";  // http://cyberdeck-lte.local:8080

// ---------- Llave simple para comandos sensibles (/at, /reset) ----------
const char *API_KEY = "CAMBIAR_API_KEY";

// ---------- APN ----------
// Confirmado Entel por IMSI (730 01). Valor documentado en las
// pruebas previas del proyecto para Entel Chile.
const char *APN = "imovil.entelpcs.cl";
// Alternativas ya probadas en el proyecto, por si esta no autentica:
// const char *APN = "bam.entelpcs.cl";       // Entel (variante)
// const char *APN = "web.tmovil.cl";         // Movistar
// const char *APN = "wap.wom.cl";            // WOM

WebServer server(8080);

// ---------- Estado global ----------
struct ModemState {
  bool    atOk          = false;
  bool    simLista       = false;
  bool    lteConectado   = false;
  bool    internetOk     = false;
  String  ip             = "";
  String  operador       = "";
  String  imei           = "";
  String  iccid          = "";
  int     csq            = 0;
  bool    gpsActivo      = false;
  bool    gpsFix         = false;
  float   latitud        = 0.0;
  float   longitud       = 0.0;
  float   altitud        = 0.0;
  int     satelites      = 0;
  String  fechaHoraGPS   = "";
  float   vBateria       = 0.0;
  float   vSolar         = 0.0;
  int     resets         = 0;
  unsigned long uptime   = 0;
  bool    staConectado   = false;
  String  staIP          = "";
  String  internetRaw    = "";
} estado;

// ---------- Registro de periféricos (Pi, M5Stick, etc.) ----------
// Cualquier dispositivo conectado a la red CyberdeckLTE puede
// "anunciarse" con: curl -d "name=PiZero2W&status=OK" http://192.168.4.1:8080/peripheral
#define MAX_PERIFERICOS 8
struct Periferico {
  String nombre = "";
  String estadoTexto = "";
  unsigned long ultimoReporte = 0;
};
Periferico perifericos[MAX_PERIFERICOS];
const unsigned long TIMEOUT_PERIFERICO = 60000;  // 60s sin reportar = offline

void actualizarPeriferico(String nombre, String est) {
  for (int i = 0; i < MAX_PERIFERICOS; i++) {
    if (perifericos[i].nombre == nombre) {
      perifericos[i].estadoTexto = est;
      perifericos[i].ultimoReporte = millis();
      return;
    }
  }
  for (int i = 0; i < MAX_PERIFERICOS; i++) {
    if (perifericos[i].nombre == "") {
      perifericos[i].nombre = nombre;
      perifericos[i].estadoTexto = est;
      perifericos[i].ultimoReporte = millis();
      return;
    }
  }
}

unsigned long tUltimoLTE = 0;
unsigned long tUltimoGPS = 0;
unsigned long tUltimoPing = 0;
const unsigned long INTERVALO_PING = 60000;
const unsigned long INTERVALO_LTE = 30000;
const unsigned long INTERVALO_GPS = 10000;

// ============================================================
//  FUNCIONES AT (basadas en el script Fase 1 del proyecto)
// ============================================================
String enviarAT(String cmd, unsigned long timeout = 3000, String terminador = "OK") {
  while (SerialAT.available()) SerialAT.read();
  SerialAT.println(cmd);
  String resp = "";
  unsigned long t = millis();
  while (millis() - t < timeout) {
    while (SerialAT.available()) {
      resp += (char)SerialAT.read();
    }
    if (resp.indexOf(terminador) >= 0 || resp.indexOf("ERROR") >= 0) break;
  }
  resp.trim();
  return resp;
}

bool atOK(String cmd, unsigned long timeout = 3000) {
  return enviarAT(cmd, timeout).indexOf("OK") >= 0;
}

String extraer(String src, String inicio, String fin) {
  int i = src.indexOf(inicio);
  if (i < 0) return "";
  i += inicio.length();
  int f = src.indexOf(fin, i);
  if (f < 0) f = src.length();
  return src.substring(i, f);
}

// ============================================================
//  ENCENDIDO DEL MODEM (con los pines que faltaban antes)
// ============================================================
void encenderModem() {
  SerialMon.println("[MODEM] Encendiendo SIM7600G-H...");

  pinMode(MODEM_PWRKEY,   OUTPUT);
  pinMode(MODEM_RST,      OUTPUT);
  pinMode(MODEM_POWER_ON, OUTPUT);

  digitalWrite(MODEM_POWER_ON, HIGH);  // habilita alimentacion del SIM7600
  digitalWrite(MODEM_RST,      HIGH);  // reset en reposo (no activo)
  digitalWrite(MODEM_PWRKEY,   LOW);
  delay(1000);
  digitalWrite(MODEM_PWRKEY,   HIGH);
  delay(6000);  // espera arranque

  SerialAT.begin(115200, SERIAL_8N1, MODEM_RX, MODEM_TX);
  delay(2000);

  for (int i = 0; i < 5; i++) {
    if (atOK("AT", 2000)) {
      SerialMon.println("[MODEM] Comunicacion OK");
      atOK("ATE0");
      atOK("AT+CMEE=2");
      estado.atOk = true;
      return;
    }
    SerialMon.printf("[MODEM] Intento %d/5 fallido...\n", i + 1);
    delay(2000);
  }
  SerialMon.println("[MODEM] No responde tras 5 intentos.");
  estado.atOk = false;
}

void resetearModem() {
  SerialMon.println("[MODEM] Reseteando modem...");
  estado.resets++;
  digitalWrite(MODEM_RST, LOW);
  delay(500);
  digitalWrite(MODEM_RST, HIGH);
  delay(5000);
  atOK("ATE0");
}

// ============================================================
//  IDENTIDAD DEL MODEM / SIM
// ============================================================
void leerIdentidad() {
  if (!estado.atOk) return;

  String cpin = enviarAT("AT+CPIN?", 5000);
  estado.simLista = (cpin.indexOf("READY") >= 0);

  if (estado.simLista) {
    String iccid = enviarAT("AT+CCID", 3000);
    estado.iccid = extraer(iccid, "AT+CCID\r\r\n", "\r\nOK");
    estado.iccid.trim();
    if (estado.iccid.length() < 5) estado.iccid = extraer(iccid, "+CCID: ", "\r");
  }

  String imei = enviarAT("AT+GSN", 3000);
  imei.replace("OK", "");
  imei.trim();
  estado.imei = imei;
}

// ============================================================
//  SENAL / OPERADOR
// ============================================================
void actualizarSenal() {
  if (!estado.atOk) return;
  String csq = enviarAT("AT+CSQ", 2000);
  String val = extraer(csq, "+CSQ: ", ",");
  if (val.length() > 0) estado.csq = val.toInt();

  String cops = enviarAT("AT+COPS?", 3000);
  estado.operador = extraer(cops, "\"", "\"");
}

// ============================================================
//  RED LTE — AT directo (CGDCONT + NETOPEN + IPADDR)
// ============================================================
bool conectarLTE() {
  if (!estado.atOk || !estado.simLista) return false;

  SerialMon.println("[LTE] Conectando a red...");

  String creg = enviarAT("AT+CREG?", 5000);
  if (creg.indexOf(",1") < 0 && creg.indexOf(",5") < 0) {
    SerialMon.println("[LTE] Aun sin registro, reintentando en el proximo ciclo...");
  }

  atOK("AT+CGDCONT=1,\"IP\",\"" + String(APN) + "\"", 5000);

  String netopen = enviarAT("AT+NETOPEN", 15000, "OK");
  if (netopen.indexOf("OK") < 0 && netopen.indexOf("already") < 0) {
    SerialMon.println("[LTE] NETOPEN: " + netopen);
  }
  delay(3000);

  String ipResp = enviarAT("AT+IPADDR", 5000);
  estado.ip = extraer(ipResp, "+IPADDR: ", "\r");
  estado.ip.trim();

  estado.lteConectado = (estado.ip.length() > 4 && estado.ip != "0.0.0.0");
  SerialMon.println(estado.lteConectado ? "[LTE] IP asignada: " + estado.ip
                                          : "[LTE] Sin IP todavia");
  return estado.lteConectado;
}

// Prueba real de conectividad — tener IP asignada no garantiza que
// realmente haya internet detras (puede haber NAT roto, APN mal
// enrutado, etc). En vez de ICMP (AT+CPING), que puede estar
// bloqueado por el CGNAT del operador aunque haya internet real,
// se prueba abrir una conexion TCP de verdad a un servidor conocido.
// Secuencia y formato de respuesta confirmados contra la referencia
// oficial de SIMCOM para SIM7500/SIM7600.
void verificarInternet() {
  if (!estado.lteConectado) {
    estado.internetOk = false;
    return;
  }
  atOK("AT+CSOCKSETPN=1", 3000);  // usar el mismo contexto PDP que CGDCONT
  while (SerialAT.available()) SerialAT.read();
  SerialAT.println("AT+CIPOPEN=0,\"TCP\",\"google.com\",80");
  String resp = "";
  unsigned long t = millis();
  while (millis() - t < 10000) {
    while (SerialAT.available()) resp += (char)SerialAT.read();
  }
  estado.internetRaw = resp;
  // +CIPOPEN: 0,0  ->  0 = conexion TCP establecida con exito
  estado.internetOk = (resp.indexOf("+CIPOPEN: 0,0") >= 0);
  atOK("AT+CIPCLOSE=0", 5000);  // liberar el socket para el proximo chequeo
}

// ============================================================
//  SMS (para el panel de control)
// ============================================================
bool enviarSMS(String numero, String mensaje) {
  atOK("AT+CMGF=1", 3000);  // modo texto
  while (SerialAT.available()) SerialAT.read();
  SerialAT.print("AT+CMGS=\"");
  SerialAT.print(numero);
  SerialAT.println("\"");
  delay(1000);  // esperar prompt '>'
  SerialAT.print(mensaje);
  SerialAT.write(0x1A);  // Ctrl+Z envia el SMS

  String resp = "";
  unsigned long t = millis();
  while (millis() - t < 10000) {
    while (SerialAT.available()) resp += (char)SerialAT.read();
    if (resp.indexOf("OK") >= 0 || resp.indexOf("ERROR") >= 0) break;
  }
  return resp.indexOf("OK") >= 0;
}

// ============================================================
//  GPS
// ============================================================
void iniciarGPS() {
  atOK("AT+CGPS=1,1", 5000);
  estado.gpsActivo = true;
}

void actualizarGPS() {
  if (!estado.gpsActivo) return;
  String resp = enviarAT("AT+CGPSINFO", 3000);
  if (resp.indexOf("+CGPSINFO:") < 0) return;
  if (resp.indexOf(",,,,,,,") >= 0) {
    estado.gpsFix = false;
    estado.satelites = 0;
    return;
  }

  String datos = extraer(resp, "+CGPSINFO: ", "\r");
  String campos[9];
  int idx = 0;
  for (int i = 0; i < 9; i++) {
    int c = datos.indexOf(",", idx);
    if (c < 0) c = datos.length();
    campos[i] = datos.substring(idx, c);
    idx = c + 1;
  }

  if (campos[0].length() > 4) {
    float latNMEA = campos[0].toFloat();
    int grados = (int)(latNMEA / 100);
    float minutos = latNMEA - grados * 100;
    estado.latitud = grados + minutos / 60.0;
    if (campos[1] == "S") estado.latitud *= -1;
  }
  if (campos[2].length() > 4) {
    float lonNMEA = campos[2].toFloat();
    int grados = (int)(lonNMEA / 100);
    float minutos = lonNMEA - grados * 100;
    estado.longitud = grados + minutos / 60.0;
    if (campos[3] == "W") estado.longitud *= -1;
  }
  estado.fechaHoraGPS = campos[4] + " " + campos[5];
  estado.altitud = campos[6].toFloat();
  estado.gpsFix = true;

  String gnss = enviarAT("AT+CGNSSINFO", 2000);
  String sats = extraer(gnss, "+CGNSSINFO: ", ",");
  if (sats.length() > 0) estado.satelites = sats.toInt();
}

// ============================================================
//  ALIMENTACION
// ============================================================
void leerAlimentacion() {
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  estado.vBateria = analogReadMilliVolts(BOARD_BAT_ADC_PIN) * 2 / 1000.0;
  estado.vSolar   = analogReadMilliVolts(BOARD_SOLAR_ADC_PIN) * 2 / 1000.0;
}

// ============================================================
//  SERVIDOR WEB (Access Point, sin necesidad de USB)
// ============================================================
void construirJSON(JsonDocument &doc) {
  doc["at_ok"]      = estado.atOk;
  doc["sim_lista"]  = estado.simLista;
  doc["imei"]       = estado.imei;
  doc["iccid"]      = estado.iccid;
  doc["lte"]        = estado.lteConectado;
  doc["internet_ok"] = estado.internetOk;
  doc["ip"]         = estado.ip;
  doc["operador"]   = estado.operador;
  doc["csq"]        = estado.csq;
  doc["gps_fix"]    = estado.gpsFix;
  doc["lat"]        = estado.latitud;
  doc["lon"]        = estado.longitud;
  doc["alt"]        = estado.altitud;
  doc["sats"]       = estado.satelites;
  doc["gps_hora"]   = estado.fechaHoraGPS;
  doc["bateria_v"]  = estado.vBateria;
  doc["solar_v"]    = estado.vSolar;
  doc["resets"]     = estado.resets;
  doc["uptime_s"]   = millis() / 1000;
  doc["dispositivos_ap"] = WiFi.softAPgetStationNum();
  doc["sta_conectado"] = estado.staConectado;
  doc["sta_ip"] = estado.staIP;
  doc["mdns"] = String(MDNS_HOST) + ".local";

  JsonArray arr = doc["perifericos"].to<JsonArray>();
  for (int i = 0; i < MAX_PERIFERICOS; i++) {
    if (perifericos[i].nombre == "") continue;
    JsonObject p = arr.add<JsonObject>();
    p["nombre"] = perifericos[i].nombre;
    p["estado"] = perifericos[i].estadoTexto;
    p["hace_s"] = (millis() - perifericos[i].ultimoReporte) / 1000;
    p["online"] = (millis() - perifericos[i].ultimoReporte) < TIMEOUT_PERIFERICO;
  }
}

// ============================================================
//  DASHBOARD HTML (servido desde el propio ESP32, sin internet)
// ============================================================
const char DASHBOARD_HTML[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="es"><head><meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>CyberdeckLTE</title><style>
:root{--bg:#0a0e14;--panel:#111722;--accent:#39ff88;--accent2:#39c2ff;--danger:#ff5566;--text:#c9d6e3;--dim:#5a6b7d}
*{box-sizing:border-box}body{background:var(--bg);color:var(--text);font-family:'Courier New',monospace;margin:0;padding:16px}
h1{color:var(--accent);font-size:1.2em;letter-spacing:2px;margin:0 0 4px}
.sub{color:var(--dim);font-size:.8em;margin-bottom:16px;display:flex;align-items:center;gap:6px}
.pulse{width:7px;height:7px;border-radius:50%;background:var(--accent);animation:pulse 2s infinite}
@keyframes pulse{0%{opacity:1}50%{opacity:.25}100%{opacity:1}}
@keyframes flash{0%{color:#fff;text-shadow:0 0 8px #fff}100%{color:inherit;text-shadow:none}}
.flash{animation:flash .6s ease}
.grid{display:grid;grid-template-columns:1fr 1fr;gap:10px}
.card{background:var(--panel);border:1px solid #1e2733;border-radius:6px;padding:12px}
.card h2{font-size:.75em;color:var(--accent2);margin:0 0 8px;text-transform:uppercase;letter-spacing:1px}
.row{display:flex;justify-content:space-between;align-items:center;font-size:.85em;padding:2px 0}
.row span:first-child{color:var(--dim)}
.dot{display:inline-block;width:8px;height:8px;border-radius:50%;margin-right:6px}
.ok{background:var(--accent);box-shadow:0 0 6px var(--accent)}
.fail{background:var(--danger);box-shadow:0 0 6px var(--danger)}
.bar-bg{background:#1e2733;border-radius:4px;height:6px;overflow:hidden;margin-top:4px}
.bar-fill{background:var(--accent);height:100%;transition:width .4s ease}
a{color:var(--accent2)}
canvas{display:block;margin-top:4px;opacity:.9}
.panel{margin-top:14px;background:var(--panel);border:1px solid #1e2733;border-radius:6px;padding:12px}
.panel h2{font-size:.75em;color:var(--accent2);margin:0 0 10px;text-transform:uppercase;letter-spacing:1px}
input,button{background:#0d131c;border:1px solid #2a3644;color:var(--text);padding:8px;border-radius:4px;font-family:inherit;font-size:.85em}
input{width:100%;margin-bottom:6px}
button{cursor:pointer;color:var(--accent);border-color:var(--accent);width:100%}
button:active{background:var(--accent);color:var(--bg)}
.out{background:#0d131c;border:1px solid #2a3644;border-radius:4px;padding:8px;margin-top:8px;font-size:.78em;white-space:pre-wrap;word-break:break-all;min-height:20px;max-height:150px;overflow-y:auto}
.perif-row{display:flex;justify-content:space-between;align-items:center;font-size:.82em;padding:4px 0;border-bottom:1px solid #1e2733}
.perif-row:last-child{border-bottom:none}
.footer{text-align:center;color:var(--dim);font-size:.7em;margin-top:16px}
</style></head><body>
<h1>&#9670; CYBERDECK // T-SIM7600G-H</h1>
<div class="sub"><span class="pulse"></span><span id="uptime">--</span> &mdash; <span id="ap-count">0</span> en AP &mdash; <span id="conn-status">conectando...</span></div>
<div class="grid">
<div class="card"><h2>LTE</h2>
<div class="row"><span><span class="dot" id="dot-lte"></span>Estado</span><span id="lte-estado">--</span></div>
<div class="row"><span><span class="dot" id="dot-internet"></span>Internet real</span><span id="internet-estado">--</span></div>
<div class="row"><span>Operador</span><span id="lte-op">--</span></div>
<div class="row"><span>IP</span><span id="lte-ip">--</span></div>
<div class="row"><span>Senal (CSQ)</span><span id="lte-csq">--</span></div>
<div class="bar-bg"><div class="bar-fill" id="bar-csq" style="width:0%"></div></div>
<canvas id="spark-csq" width="220" height="28"></canvas></div>
<div class="card"><h2>GPS</h2>
<div class="row"><span><span class="dot" id="dot-gps"></span>Fix</span><span id="gps-fix">--</span></div>
<div class="row"><span>Satelites</span><span id="gps-sats">--</span></div>
<div class="row"><span>Coords</span><span id="gps-coords">--</span></div>
<div class="row"><span>Hora GPS</span><span id="gps-hora">--</span></div>
<div class="row"><a id="gps-maps" href="#" target="_blank">Ver en Google Maps &rarr;</a></div></div>
<div class="card"><h2>Alimentacion</h2>
<div class="row"><span>Bateria</span><span id="bat-v">--</span></div>
<div class="bar-bg"><div class="bar-fill" id="bar-bat" style="width:0%"></div></div>
<canvas id="spark-bat" width="220" height="28"></canvas>
<div class="row"><span>Solar</span><span id="sol-v">--</span></div></div>
<div class="card"><h2>Sistema</h2>
<div class="row"><span><span class="dot" id="dot-sim"></span>SIM</span><span id="sim-estado">--</span></div>
<div class="row"><span>ICCID</span><span id="iccid" style="font-size:.75em">--</span></div>
<div class="row"><span>IMEI</span><span id="imei" style="font-size:.75em">--</span></div>
<div class="row"><span>Resets</span><span id="resets">--</span></div></div>
</div>
<div class="panel"><h2>Conectividad</h2>
<div class="row"><span><span class="dot" id="dot-ap"></span>AP CyberdeckLTE</span><span id="ap-info">--</span></div>
<div class="row"><span><span class="dot" id="dot-sta"></span>Red de casa</span><span id="sta-info">--</span></div>
<div class="row"><span>mDNS</span><span id="mdns-info">--</span></div></div>
<div class="panel"><h2>Perifericos (Pi, M5Stick, otros)</h2>
<div id="perif-lista" style="font-size:.85em;color:var(--dim)">Ninguno reportado todavia.</div>
<div class="out" style="margin-top:8px;font-size:.72em">POST a /peripheral con name= y status=. Ej: curl -d "name=PiZero2W&status=OK" http://cyberdeck-lte.local:8080/peripheral</div></div>
<div class="panel"><h2>Control</h2>
<button onclick="resetModem()">&#9888; Resetear modem</button>
<div class="out" id="out-reset"></div></div>
<div class="panel"><h2>Comando AT directo</h2>
<input id="at-cmd" placeholder="AT+CSQ">
<button onclick="enviarAT()">Enviar</button>
<div class="out" id="out-at"></div></div>
<div class="panel"><h2>Enviar SMS</h2>
<input id="sms-to" placeholder="+56912345678">
<input id="sms-msg" placeholder="Mensaje">
<button onclick="enviarSMS()">Enviar SMS</button>
<div class="out" id="out-sms"></div></div>
<div class="panel"><h2>Bandeja de SMS</h2>
<button onclick="verInbox()">Actualizar bandeja</button>
<div class="out" id="out-inbox"></div></div>
<div class="footer">CyberdeckLTE API &mdash; /status /gps /at /reset /sms /sms/inbox /peripheral</div>
<script>
var API_KEY='CAMBIAR_API_KEY';
var histBat=[],histCsq=[];
function setVal(id,val){
var el=document.getElementById(id);
if(el.textContent!==val){el.textContent=val;el.classList.remove('flash');void el.offsetWidth;el.classList.add('flash');}
}
function pushHist(arr,v,max){arr.push(v);if(arr.length>max)arr.shift();}
function drawSpark(id,arr,min,max){
var c=document.getElementById(id);var ctx=c.getContext('2d');
ctx.clearRect(0,0,c.width,c.height);
if(arr.length<2)return;
ctx.strokeStyle='#39ff88';ctx.lineWidth=1.5;ctx.beginPath();
arr.forEach(function(v,i){
var x=i/(arr.length-1)*c.width;
var y=c.height-((v-min)/(max-min))*c.height;
y=Math.max(0,Math.min(c.height,y));
if(i===0)ctx.moveTo(x,y);else ctx.lineTo(x,y);
});
ctx.stroke();
}
function actualizar(){
fetch('/status').then(r=>r.json()).then(d=>{
document.getElementById('conn-status').textContent='en linea';
setVal('uptime','uptime '+d.uptime_s+'s');
setVal('ap-count',d.dispositivos_ap);
setVal('lte-estado',d.lte?'conectado':'desconectado');
document.getElementById('dot-lte').className='dot '+(d.lte?'ok':'fail');
setVal('internet-estado',d.internet_ok?'SI':'NO');
document.getElementById('dot-internet').className='dot '+(d.internet_ok?'ok':'fail');
setVal('lte-op',d.operador||'--');
setVal('lte-ip',d.ip||'--');
setVal('lte-csq',d.csq+'/31');
document.getElementById('bar-csq').style.width=Math.min(100,d.csq/31*100)+'%';
pushHist(histCsq,d.csq,30);drawSpark('spark-csq',histCsq,0,31);
setVal('gps-fix',d.gps_fix?'SI':'buscando...');
document.getElementById('dot-gps').className='dot '+(d.gps_fix?'ok':'fail');
setVal('gps-sats',d.sats);
setVal('gps-coords',d.lat.toFixed(5)+', '+d.lon.toFixed(5));
setVal('gps-hora',d.gps_hora||'--');
document.getElementById('gps-maps').href='https://maps.google.com/?q='+d.lat+','+d.lon;
setVal('bat-v',d.bateria_v.toFixed(2)+' V');
var pct=Math.max(0,Math.min(100,(d.bateria_v-3.3)/(4.2-3.3)*100));
document.getElementById('bar-bat').style.width=pct+'%';
pushHist(histBat,d.bateria_v,30);drawSpark('spark-bat',histBat,3.3,4.3);
setVal('sol-v',d.solar_v.toFixed(2)+' V');
setVal('sim-estado',d.sim_lista?'lista':'error');
document.getElementById('dot-sim').className='dot '+(d.sim_lista?'ok':'fail');
setVal('iccid',d.iccid||'--');
setVal('imei',d.imei||'--');
setVal('resets',d.resets);
document.getElementById('dot-ap').className='dot ok';
setVal('ap-info',d.dispositivos_ap+' dispositivo(s) conectado(s)');
document.getElementById('dot-sta').className='dot '+(d.sta_conectado?'ok':'fail');
setVal('sta-info',d.sta_conectado?d.sta_ip:'sin conexion');
setVal('mdns-info','http://'+d.mdns+':8080');
var pl=document.getElementById('perif-lista');
if(d.perifericos&&d.perifericos.length>0){
pl.innerHTML='';
d.perifericos.forEach(function(p){
var row=document.createElement('div');
row.className='perif-row';
row.innerHTML='<span><span class="dot '+(p.online?'ok':'fail')+'"></span>'+p.nombre+'</span><span>'+p.estado+' &mdash; hace '+p.hace_s+'s</span>';
pl.appendChild(row);
});
}else{pl.textContent='Ninguno reportado todavia.';}
}).catch(e=>{document.getElementById('conn-status').textContent='sin respuesta';});
}
setInterval(actualizar,2000);actualizar();
function resetModem(){
document.getElementById('out-reset').textContent='reseteando...';
fetch('/reset?key='+API_KEY).then(r=>r.json()).then(d=>{document.getElementById('out-reset').textContent=JSON.stringify(d);});
}
function enviarAT(){
var cmd=document.getElementById('at-cmd').value;
document.getElementById('out-at').textContent='enviando...';
fetch('/at?key='+API_KEY+'&cmd='+encodeURIComponent(cmd)).then(r=>r.text()).then(t=>{document.getElementById('out-at').textContent=t;});
}
function enviarSMS(){
var to=document.getElementById('sms-to').value;
var msg=document.getElementById('sms-msg').value;
document.getElementById('out-sms').textContent='enviando...';
var p=new URLSearchParams();p.append('to',to);p.append('msg',msg);
fetch('/sms',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:p})
.then(r=>r.json()).then(d=>{document.getElementById('out-sms').textContent=JSON.stringify(d);});
}
function verInbox(){
document.getElementById('out-inbox').textContent='consultando...';
fetch('/sms/inbox').then(r=>r.text()).then(t=>{document.getElementById('out-inbox').textContent=t;});
}
</script></body></html>
)rawliteral";

void configurarServidor() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, AP_PASS);
  SerialMon.print("[AP] Red creada: ");
  SerialMon.println(AP_SSID);
  SerialMon.print("[AP] IP: ");
  SerialMon.println(WiFi.softAPIP());

  // Se une TAMBIEN a la red de casa, sin dejar de ser AP.
  // No bloquea si falla — el AP sigue funcionando igual.
  SerialMon.printf("[STA] Uniendose a '%s'...\n", HOME_SSID);
  WiFi.begin(HOME_SSID, HOME_PASS);
  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 10000) {
    delay(300);
  }
  estado.staConectado = (WiFi.status() == WL_CONNECTED);
  if (estado.staConectado) {
    estado.staIP = WiFi.localIP().toString();
    SerialMon.print("[STA] Conectado, IP: ");
    SerialMon.println(estado.staIP);
  } else {
    SerialMon.println("[STA] Sin conexion a la red de casa (el AP sigue activo igual).");
  }

  if (MDNS.begin(MDNS_HOST)) {
    MDNS.addService("http", "tcp", 8080);
    SerialMon.printf("[mDNS] Disponible en http://%s.local:8080\n", MDNS_HOST);
  }

  ArduinoOTA.setHostname(MDNS_HOST);
  ArduinoOTA.setPassword(API_KEY);
  ArduinoOTA.onStart([]() {
    SerialMon.println("[OTA] Iniciando actualizacion...");
  });
  ArduinoOTA.onEnd([]() {
    SerialMon.println("[OTA] Completada, reiniciando.");
  });
  ArduinoOTA.onError([](ota_error_t error) {
    SerialMon.printf("[OTA] Error %u\n", error);
  });
  ArduinoOTA.begin();
  SerialMon.println("[OTA] Listo para recibir actualizaciones por WiFi.");

  server.on("/", []() {
    server.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
    server.send_P(200, "text/html", DASHBOARD_HTML);
  });

  server.on("/status", []() {
    JsonDocument doc;
    construirJSON(doc);
    String out;
    serializeJsonPretty(doc, out);
    server.send(200, "application/json", out);
  });

  server.on("/gps", []() {
    JsonDocument doc;
    doc["fix"] = estado.gpsFix;
    doc["lat"] = estado.latitud;
    doc["lon"] = estado.longitud;
    doc["alt"] = estado.altitud;
    doc["sats"] = estado.satelites;
    doc["hora"] = estado.fechaHoraGPS;
    String out;
    serializeJsonPretty(doc, out);
    server.send(200, "application/json", out);
  });

  server.on("/reset", []() {
    if (server.arg("key") != API_KEY) {
      server.send(401, "application/json", "{\"error\":\"key invalida\"}");
      return;
    }
    resetearModem();
    bool ok = conectarLTE();
    JsonDocument doc;
    doc["ok"] = true;
    doc["lte"] = ok;
    doc["resets"] = estado.resets;
    String out;
    serializeJson(doc, out);
    server.send(200, "application/json", out);
  });

  server.on("/at", []() {
    if (server.arg("key") != API_KEY) {
      server.send(401, "text/plain", "key invalida");
      return;
    }
    if (!server.hasArg("cmd")) {
      server.send(400, "text/plain", "Falta parametro cmd");
      return;
    }
    String resp = enviarAT(server.arg("cmd"), 5000);
    server.send(200, "text/plain", resp);
  });

  server.on("/sms", HTTP_POST, []() {
    if (server.hasArg("to") && server.hasArg("msg")) {
      bool ok = enviarSMS(server.arg("to"), server.arg("msg"));
      JsonDocument doc;
      doc["ok"] = ok;
      String out;
      serializeJson(doc, out);
      server.send(200, "application/json", out);
    } else {
      server.send(400, "application/json", "{\"error\":\"faltan parametros to y msg\"}");
    }
  });

  server.on("/sms/inbox", []() {
    String resp = enviarAT("AT+CMGL=\"ALL\"", 8000, "OK");
    server.send(200, "text/plain", resp);
  });

  server.on("/internet/raw", []() {
    server.send(200, "text/plain", estado.internetRaw.length() ? estado.internetRaw : "(todavia no se ha ejecutado ningun chequeo)");
  });

  server.on("/peripheral", HTTP_POST, []() {
    if (server.hasArg("name")) {
      String est = server.hasArg("status") ? server.arg("status") : "OK";
      actualizarPeriferico(server.arg("name"), est);
      server.send(200, "application/json", "{\"ok\":true}");
    } else {
      server.send(400, "application/json", "{\"error\":\"falta parametro name\"}");
    }
  });

  server.begin();
  SerialMon.println("[HTTP] Servidor en puerto 8080");
}

// ============================================================
//  DIAGNOSTICO INICIAL CON RESUMEN
// ============================================================
void diagnosticoInicial() {
  SerialMon.println();
  SerialMon.println("========== DIAGNOSTICO INICIAL ==========");
  SerialMon.printf("Chip: %s, %d nucleos\n", ESP.getChipModel(), ESP.getChipCores());
  SerialMon.printf("Bateria: %.2f V | Solar: %.2f V\n", estado.vBateria, estado.vSolar);
  SerialMon.printf("Modem AT: %s\n", estado.atOk ? "OK" : "FALLO");
  SerialMon.printf("SIM: %s\n", estado.simLista ? "LISTA" : "FALLO");
  SerialMon.printf("IMEI: %s | ICCID: %s\n", estado.imei.c_str(), estado.iccid.c_str());
  SerialMon.printf("CSQ: %d | Operador: %s\n", estado.csq, estado.operador.c_str());
  SerialMon.printf("LTE datos: %s | IP: %s\n", estado.lteConectado ? "OK" : "FALLO", estado.ip.c_str());
  SerialMon.printf("GPS fix: %s\n", estado.gpsFix ? "SI" : "esperando...");
  SerialMon.println("==========================================");
  SerialMon.printf("[AP] Conecta tu equipo a '%s' y visita http://%s:8080/status\n",
                    AP_SSID, WiFi.softAPIP().toString().c_str());
  SerialMon.println("Ya puedes desconectar el USB si quieres probar solo con bateria.");
}

// ============================================================
//  SETUP / LOOP
// ============================================================
void setup() {
  SerialMon.begin(115200);
  delay(2000);
  SerialMon.println("== LilyGo T-SIM7600G-H - Diagnostico + WiFi AP ==");

  leerAlimentacion();
  encenderModem();
  leerIdentidad();
  actualizarSenal();
  conectarLTE();
  iniciarGPS();

  configurarServidor();
  diagnosticoInicial();
}

void loop() {
  unsigned long ahora = millis();
  estado.uptime = ahora / 1000;

  server.handleClient();
  ArduinoOTA.handle();

  if (ahora - tUltimoGPS > INTERVALO_GPS) {
    actualizarGPS();
    tUltimoGPS = ahora;
  }

  if (ahora - tUltimoLTE > INTERVALO_LTE) {
    leerAlimentacion();
    actualizarSenal();
    if (!estado.lteConectado) {
      conectarLTE();
    }
    tUltimoLTE = ahora;
  }

  if (ahora - tUltimoPing > INTERVALO_PING) {
    verificarInternet();
    tUltimoPing = ahora;
  }

  delay(50);
}
