# Gateway LTE con ESP32 y panel en Node-RED

Firmware para una placa LilyGO T-SIM7600G-H (ESP32 + módem SIM7600G-H) que funciona como gateway LTE portátil, con GPS, panel web propio y actualización por Wi-Fi. Se complementa con un flujo de Node-RED en una Raspberry Pi que guarda el historial, publica por MQTT y muestra gráficos.

## Arquitectura

```
  Teléfono / PC ──Wi-Fi──► ESP32 (AP "CyberdeckLTE" + cliente de la red local)
                              │  servidor HTTP :8080 · mDNS · OTA
                              │  UART (comandos AT)
                              ▼
                           SIM7600G-H ──► LTE + GPS

  Raspberry Pi (Node-RED) ──cada 10 s──► GET /status
        │  historial en archivo JSONL
        │  MQTT: cyberdeck/lilygo/status (retenido)
        └─ panel de escritorio en /cyberdeck con gráficos históricos
```

## Firmware (`firmware/cyberdeck_lte_gateway`)

- **Modo AP + STA:** crea su propia red y, al mismo tiempo, se une a la red local, así la Pi lo alcanza sin cambiar de red.
- **Conexión LTE con comandos AT directos** (`CGDCONT`, `NETOPEN`, `IPADDR`).
- **Prueba de internet real** abriendo una conexión TCP (`CIPOPEN`). Tener IP asignada no garantiza salida a internet.
- **GPS** con `CGPSINFO`: coordenadas, altitud, hora y satélites.
- **Panel web** servido desde el ESP32, con actualización cada 2 s y mini gráficos de señal y batería.
- **API HTTP:** `/status`, `/gps`, `/at`, `/reset`, `/sms`, `/sms/inbox`, `/peripheral`, `/internet/raw`.
- **Registro de periféricos:** otros equipos de la red (la Pi, por ejemplo) se anuncian con un POST a `/peripheral`.
- **mDNS** (`cyberdeck-lte.local`) y **OTA** con clave.

### Configuración

Antes de compilar, reemplazar en el sketch:

| Constante | Valor |
| --- | --- |
| `HOME_SSID` / `HOME_PASS` | Red Wi-Fi local |
| `AP_PASS` | Clave del punto de acceso (mínimo 8 caracteres) |
| `API_KEY` | Clave para `/at`, `/reset` y OTA (también en el JavaScript del panel) |
| `APN` | APN del operador |

Placa: **ESP32 Wrover Module**. Librería: **ArduinoJson**.

```bash
arduino-cli compile --fqbn esp32:esp32:esp32wrover firmware/cyberdeck_lte_gateway
```

## Pruebas previas (`firmware/pruebas`)

Las versiones anteriores quedan como registro de cómo se llegó al firmware final:

| Sketch | Qué valida |
| --- | --- |
| `sim7600_basico` | Que Wi-Fi, LTE y GPS arranquen, usando la librería TinyGSM |
| `sim7600_diagnostico` | Informe completo por sección (ESP32, batería, Wi-Fi, módem, SIM, red, datos, GPS) con resumen OK/FALLO |
| `sim7600_wifi_diagnostico` | Primera versión con AP propio, panel web y comandos AT directos |

## Flujo de Node-RED (`node-red/cyberdeck_flow_nodered.json`)

- Consulta `/status` cada 10 s y agrega cada lectura con marca de tiempo a un archivo JSONL, que sobrevive a los reinicios.
- Publica el último estado en MQTT con retención.
- Anuncia la Pi como periférico cada 60 s.
- Sirve un panel de escritorio en `/cyberdeck` con historial de batería, señal, satélites y resets.
- Incluye `/cyberdeck/sketch` y `/cyberdeck/flash` para compilar y subir el firmware por OTA desde la Pi.

Para importarlo: menú de Node-RED → Importar → pegar el JSON. Ajustar las rutas `/home/pi/` y la clave OTA.

## Decisiones y problemas resueltos

- **El módem no arrancaba:** faltaba llevar a HIGH el pin de alimentación del SIM7600 (GPIO23).
- **TinyGSM informaba fallo de datos aunque la conexión estaba abierta:** se reemplazó por comandos AT directos.
- **El ping no servía para probar internet:** la red del operador bloquea ICMP, así que se prueba con una conexión TCP.

## Limitaciones conocidas

- La lectura de batería por ADC entrega valores anómalos. Falta medir el divisor con multímetro.
- La clave de la API va incluida en el HTML del panel, así que cualquiera conectado al AP puede verla. Sirve para uso personal en red propia, no como seguridad real.

## Cómo se desarrolló

Desarrollado con asistencia de IA. Las pruebas en hardware, el diagnóstico de fallas y las decisiones son mías.
