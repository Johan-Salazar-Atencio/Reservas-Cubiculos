/*
 * Maqueta de cubículo – ESP32 conectado a la página de reservas.
 *
 * La maqueta representa UN cubículo de la página (por defecto el 1):
 *   - 1 sensor PIR HC-SR501
 *   - 1 tira LED RGB común (4 pines: +12V/+5V, R, G, B) manejada con 3 transistores/MOSFET
 *   - 1 DFPlayer Mini con parlante para los sonidos
 *
 * Habla con el backend por HTTP(S) usando la cabecera X-Sensor-Token:
 *   POST /api/sensores/{n}/presencia   cuando el PIR detecta a alguien
 *   GET  /api/sensores/{n}/estado      cada ~3 s, para saber qué luz mostrar (también cuenta como latido)
 *
 * Librerías (Gestor de librerías del Arduino IDE):
 *   - ArduinoJson (Benoit Blanchon) 7.x
 *   - DFRobotDFPlayerMini
 * Placa: "ESP32 Dev Module" (paquete esp32 de Espressif 2.x o 3.x).
 *
 * Antes de compilar: copia ejemplo_secrets.h como secrets.h y pon tu WiFi, la dirección del servidor y el token.
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include <DFRobotDFPlayerMini.h>
#include "secrets.h"

// ------------------------------------------------------------------ Hardware (ajusta a tu maqueta)
const int NUMERO_CUBICULO = 1;     // qué cubículo de la página representa esta maqueta (1 a 4)
const int PIN_PIR         = 27;    // OUT del HC-SR501

// Tira RGB común: cada color va a la compuerta de un transistor/MOSFET.
// En esta maqueta el rojo y el verde de la tira están cruzados respecto a la etiqueta R/G: el rojo sale por D18.
const int PIN_ROJO  = 18;
const int PIN_VERDE = 19;
const int PIN_AZUL  = 21;
const uint8_t BRILLO = 255;        // 0-255, brillo máximo de la tira
// false: con MOSFET/transistor NPN (lo normal: más señal = más luz).
// true:  si la tira se enciende al revés (prendida cuando debería estar apagada).
const bool INVERTIR_PWM = false;

const int PIN_DFPLAYER_RX = 16;    // RX del ESP32  <- TX del DFPlayer
const int PIN_DFPLAYER_TX = 17;    // TX del ESP32  -> RX del DFPlayer (con resistencia de 1 kΩ)
const int VOLUMEN         = 30;    // 0-30 (30 = máximo)

// Pistas en la microSD: carpeta /mp3 con 0001.mp3, 0002.mp3, ...
const int PISTA_BIENVENIDA_INDIVIDUAL = 1;
const int PISTA_BIENVENIDA_GRUPO      = 2;
const int PISTA_AVISO_5_MIN           = 3;
const int PISTA_DESPEDIDA             = 4;

// ------------------------------------------------------------------ Tiempos
const unsigned long CALENTAMIENTO_PIR_MS  = 45000; // el HC-SR501 da falsos positivos al encender
const unsigned long CICLO_ESTADO_MS       = 3000;  // preguntar el estado cada 3 s
const unsigned long REPETIR_PRESENCIA_MS  = 5000;  // mientras el PIR siga activo, reportar como máximo cada 5 s
const unsigned long TIMEOUT_HTTP_MS       = 4000;  // por internet (HTTPS) la conexión tarda más que en la red local
const int           FALLOS_PARA_SIN_RED   = 3;     // tras 3 fallos seguidos se pasa al modo sin conexión
const unsigned long LUZ_SIN_RED_MS        = 60000; // sin servidor: PIR -> luz azul durante 1 min
const unsigned long REINTENTO_WIFI_MS     = 10000;

// ------------------------------------------------------------------ Estado
String luzActual = "APAGADA";   // APAGADA | AMBAR | AZUL | ROJO | VIOLETA
String estadoActual = "";       // LIBRE | RESERVADO | OCUPADO | POR_TERMINAR | OCUPADO_ADMIN | MANTENIMIENTO | CERRADO
int fallos = 0;
bool pirAnterior = false;
unsigned long ultimaPresenciaEnviada = 0;
unsigned long ultimoMovimiento = 0;
bool huboMovimiento = false;

HardwareSerial serialDf(2);
DFRobotDFPlayerMini dfplayer;
bool hayDfplayer = false;

unsigned long inicio = 0;
unsigned long ultimaConsulta = 0;
unsigned long ultimoIntentoWifi = 0;

// ------------------------------------------------------------------ Tira RGB (PWM)
const int PWM_FRECUENCIA = 5000;
const int PWM_RESOLUCION = 8;      // 0-255

void prepararPwm(int pin, int canal) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  (void)canal;
  ledcAttach(pin, PWM_FRECUENCIA, PWM_RESOLUCION);
#else
  ledcSetup(canal, PWM_FRECUENCIA, PWM_RESOLUCION);
  ledcAttachPin(pin, canal);
#endif
}

void escribirPwm(int pin, int canal, uint8_t valor) {
  uint8_t v = (uint16_t)valor * BRILLO / 255;
  if (INVERTIR_PWM) v = 255 - v;
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  (void)canal;
  ledcWrite(pin, v);
#else
  (void)pin;
  ledcWrite(canal, v);
#endif
}

void ponerColor(uint8_t r, uint8_t g, uint8_t b) {
  escribirPwm(PIN_ROJO, 0, r);
  escribirPwm(PIN_VERDE, 1, g);
  escribirPwm(PIN_AZUL, 2, b);
}

void ponerLuz(const String& luz) {
  if (luz == "AMBAR")        ponerColor(255, 90, 0);
  else if (luz == "AZUL")    ponerColor(0, 40, 255);
  else if (luz == "ROJO")    ponerColor(255, 0, 0);
  else if (luz == "VIOLETA") ponerColor(150, 0, 255);
  else                       ponerColor(0, 0, 0);   // APAGADA
}

// ------------------------------------------------------------------ Sonido
void reproducir(int pista) {
  Serial.printf("  >> sonido: pista %d\n", pista);
  // playMp3Folder busca /mp3/000N.mp3 por su nombre; play(N) dependería del orden en que se copiaron los archivos.
  if (hayDfplayer) dfplayer.playMp3Folder(pista);
}

// ------------------------------------------------------------------ Luz según el estado
bool sinRed() {
  return WiFi.status() != WL_CONNECTED || fallos >= FALLOS_PARA_SIN_RED;
}

void actualizarLuz() {
  if (sinRed()) {
    // Sin servidor la maqueta sigue funcionando sola: si hay movimiento, luz azul un rato.
    bool reciente = huboMovimiento && millis() - ultimoMovimiento < LUZ_SIN_RED_MS;
    ponerLuz(reciente ? "AZUL" : "APAGADA");
  } else {
    ponerLuz(luzActual);
  }
}

// ------------------------------------------------------------------ Servidor
bool esOcupado(const String& estado) {
  return estado == "OCUPADO" || estado == "POR_TERMINAR";
}

/** Aplica la respuesta del servidor: guarda la luz y decide qué sonido toca por el cambio de estado. */
void aplicarRespuesta(const String& cuerpo) {
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, cuerpo);
  if (err) {
    Serial.printf("JSON invalido (%s)\n", err.c_str());
    return;
  }
  String luz = doc["luz"] | "APAGADA";
  String estado = doc["estado"] | "";
  String tipo = doc["tipoReserva"] | "";
  bool checkIn = doc["checkInConfirmado"] | false;
  bool conocido = estadoActual.length() > 0; // justo al arrancar no se reproduce nada

  if (checkIn) {
    reproducir(tipo == "GRUPO" ? PISTA_BIENVENIDA_GRUPO : PISTA_BIENVENIDA_INDIVIDUAL);
  } else if (conocido && luz == "ROJO" && luzActual != "ROJO") {
    reproducir(PISTA_AVISO_5_MIN);
  } else if (conocido && esOcupado(estadoActual) && !esOcupado(estado)) {
    reproducir(PISTA_DESPEDIDA);
  }

  if (estado != estadoActual || luz != luzActual) {
    Serial.printf("Cubiculo %d: %s / luz %s\n", NUMERO_CUBICULO, estado.c_str(), luz.c_str());
  }
  luzActual = luz;
  estadoActual = estado;
}

/**
 * Un intento de petición con una conexión nueva (reutilizar la misma conexión segura entre peticiones
 * provocaba fallos intermitentes "connection refused"). Devuelve el código HTTP o un número negativo
 * si no se pudo conectar; con 200 deja la respuesta en `cuerpo`.
 */
int pedir(const char* metodo, const String& url, String& cuerpo) {
  WiFiClientSecure seguro;
  WiFiClient plano;
  WiFiClient* cliente = &plano;
  if (url.startsWith("https://")) {
    // Servidor publicado en internet. No se verifica el certificado (setInsecure): basta para la maqueta,
    // pero para un despliegue real conviene cargar el certificado raíz con setCACert().
    seguro.setInsecure();
    cliente = &seguro;
  }
  HTTPClient http;
  http.setConnectTimeout(TIMEOUT_HTTP_MS);
  http.setTimeout(TIMEOUT_HTTP_MS);
  http.setReuse(false);
  if (!http.begin(*cliente, url)) return -1;
  http.addHeader("X-Sensor-Token", SENSOR_TOKEN);
  http.addHeader("ngrok-skip-browser-warning", "1"); // si el servidor se publica con ngrok gratis, evita su página de aviso
  int codigo = strcmp(metodo, "POST") == 0 ? http.POST("") : http.GET();
  if (codigo == 200) cuerpo = http.getString();
  http.end();
  return codigo;
}

/** Llama a /api/sensores/{n}/{accion}; si no logra conectar, reintenta una vez. Devuelve true con HTTP 200. */
bool llamar(const char* metodo, const char* accion) {
  if (WiFi.status() != WL_CONNECTED) return false;
  String url = String(SERVIDOR) + "/api/sensores/" + NUMERO_CUBICULO + "/" + accion;
  String cuerpo;
  int codigo = pedir(metodo, url, cuerpo);
  if (codigo < 0) {           // falló la conexión (no una respuesta del servidor): un reintento rápido
    delay(200);
    codigo = pedir(metodo, url, cuerpo);
  }
  bool ok = codigo == 200;
  if (ok) {
    fallos = 0;
    aplicarRespuesta(cuerpo);
  } else {
    fallos++;
    if (codigo == 401 || codigo == 403) {
      Serial.printf("El servidor rechazo el token (HTTP %d). Revisa SENSOR_TOKEN.\n", codigo);
    } else if (codigo == 404) {
      Serial.printf("El cubiculo %d no existe en el servidor (HTTP 404).\n", NUMERO_CUBICULO);
    } else {
      Serial.printf("%s %s fallo (%d %s)\n", metodo, accion, codigo, HTTPClient::errorToString(codigo).c_str());
    }
  }
  return ok;
}

// ------------------------------------------------------------------ PIR
void leerSensor() {
  unsigned long ahora = millis();
  bool calentando = ahora - inicio < CALENTAMIENTO_PIR_MS;
  bool pir = digitalRead(PIN_PIR) == HIGH;
  if (pir && !calentando) {
    ultimoMovimiento = ahora;
    huboMovimiento = true;
    bool flanco = !pirAnterior;
    if (flanco || ahora - ultimaPresenciaEnviada >= REPETIR_PRESENCIA_MS) {
      ultimaPresenciaEnviada = ahora;
      Serial.println("Movimiento detectado");
      llamar("POST", "presencia");
    }
  }
  pirAnterior = pir;
}

// ------------------------------------------------------------------ WiFi
void conectarWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_CLAVE);
  Serial.printf("Conectando a %s", WIFI_SSID);
  unsigned long t = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t < 15000) {
    delay(300);
    Serial.print(".");
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nWiFi listo. IP de la maqueta: %s  Servidor: %s\n", WiFi.localIP().toString().c_str(), SERVIDOR);
  } else {
    Serial.println("\nSin WiFi: la maqueta funciona sola (PIR -> luz azul) y reintenta en segundo plano.");
  }
  ultimoIntentoWifi = millis();
}

void vigilarWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - ultimoIntentoWifi >= REINTENTO_WIFI_MS) {
    ultimoIntentoWifi = millis();
    Serial.println("Reintentando WiFi...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_CLAVE);
  }
}

// ------------------------------------------------------------------ Arduino
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.printf("\n== Maqueta del cubiculo %d ==\n", NUMERO_CUBICULO);

  pinMode(PIN_PIR, INPUT);

  prepararPwm(PIN_ROJO, 0);
  prepararPwm(PIN_VERDE, 1);
  prepararPwm(PIN_AZUL, 2);
  // Prueba de la tira al arrancar: rojo, verde, azul (si un color no sale, revisa ese cable/transistor).
  ponerColor(255, 0, 0); delay(400);
  ponerColor(0, 255, 0); delay(400);
  ponerColor(0, 0, 255); delay(400);
  ponerColor(40, 40, 40);  // blanco tenue mientras arranca

  serialDf.begin(9600, SERIAL_8N1, PIN_DFPLAYER_RX, PIN_DFPLAYER_TX);
  hayDfplayer = dfplayer.begin(serialDf);
  if (hayDfplayer) {
    dfplayer.volume(VOLUMEN);
    Serial.println("DFPlayer listo.");
  } else {
    Serial.println("DFPlayer no responde (cableado o microSD?). Sigo sin sonido.");
  }

  conectarWifi();
  inicio = millis();
  Serial.printf("Calentando el PIR %lu s...\n", CALENTAMIENTO_PIR_MS / 1000);
  ponerLuz("APAGADA");
}

void loop() {
  vigilarWifi();
  leerSensor();

  if (millis() - ultimaConsulta >= CICLO_ESTADO_MS) {
    ultimaConsulta = millis();
    llamar("GET", "estado");
  }

  actualizarLuz();
  delay(20);
}
