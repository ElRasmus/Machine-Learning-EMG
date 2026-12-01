/*
  MyoTurtle – Demo en tiempo real: Random Forest + Bluetooth (BLE)
  ------------------------------------------------------------------
  - Lee la ENVOLVENTE lineal del EMG (la que ya entrega tu circuito) en un pin ADC1.
  - Muestrea a 1000 Hz y clasifica REPOSO / CONTRACCIÓN con tu Random Forest (model.h de Colab),
    con las MISMAS ventanas del entrenamiento: 250 muestras, paso de 125, [media, RMS, std, máximo] de ENV en volts.
  - Manda por BLE (notificaciones, 50 por segundo) la envolvente y el estado a la página web (Bluefy).

  Archivos en la MISMA carpeta del sketch:
      firmware_MyoTurtle_Demo.ino   (este archivo)
      model.h                       (lo exportas de Colab con micromlgen)

  Arduino IDE: placa "ESP32 Dev Module". Si te dice que el sketch es muy grande:
      Herramientas > Partition Scheme > "Huge APP (3MB No OTA/1MB SPIFFS)"
*/
#include <Arduino.h>
#include <stdint.h>
#include <math.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include "model.h"

// ======================== CONFIGURACIÓN (ajusta esto) ========================
#define PIN_ENV   34   // salida de la ENVOLVENTE lineal (pin ADC1: GPIO 32-39)

// Cómo se obtienen los volts. Debe ser IGUAL a como se obtuvo la columna 'volts' de tu dataset
// (mira el sketch con el que grabaste los datos):
//   0 = analogReadMilliVolts(pin) / 1000   (ADC calibrado de fábrica del ESP32)
//   1 = analogRead(pin) * 3.3 / 4095       (conversión lineal simple)
#define VOLTS_MODO 0

#define NOMBRE_BLE        "MyoTurtle"
#define PERIODO_ENVIO_MS  20          // 20 ms = 50 paquetes por segundo
#define EMG_DEBOUNCE      2           // predicciones seguidas iguales para cambiar de estado (1 = más rápido)

// UUIDs: deben ser IGUALES a los del index.html
#define SERVICE_UUID  "7a1c0001-5e3d-4b8a-9c1f-6d2e8b3a4f10"
#define CHAR_UUID     "7a1c0002-5e3d-4b8a-9c1f-6d2e8b3a4f10"
// =============================================================================

#if defined(configTICK_RATE_HZ) && (configTICK_RATE_HZ < 1000)
#error "El tick de FreeRTOS debe ser de 1000 Hz para muestrear a 1 kHz"
#endif

constexpr int EMG_WINDOW = 250;   // 250 ms a 1000 Hz
constexpr int EMG_STEP   = 125;   // 50 % de traslape

// ----------------------------- Detector (Random Forest) -----------------------------
class EmgDetector {
public:
  // Llamar una vez por muestra de ENV (en volts). Devuelve true cuando hay una predicción nueva.
  bool push(float volts) {
    buf[head] = volts;
    head = (head + 1) % EMG_WINDOW;
    if (count < EMG_WINDOW) count++;
    sinceLast++;
    if (count < EMG_WINDOW || sinceLast < EMG_STEP) return false;
    sinceLast = 0;

    float sum = 0, sumSq = 0, mx = buf[0];
    for (int i = 0; i < EMG_WINDOW; i++) {
      float v = buf[i];
      sum += v; sumSq += v * v;
      if (v > mx) mx = v;
    }
    float mean = sum / EMG_WINDOW;
    float rms  = sqrtf(sumSq / EMG_WINDOW);
    float acc = 0;
    for (int i = 0; i < EMG_WINDOW; i++) { float d = buf[i] - mean; acc += d * d; }
    float stdv = sqrtf(acc / EMG_WINDOW);          // desviación estándar poblacional (igual que np.std)

    float feats[4] = { mean, rms, stdv, mx };      // mismo orden que en Colab
    lastRaw = clf.predict(feats);                  // 0 = reposo, 1 = contracción

    if (lastRaw == cur) streak = 0;
    else if (++streak >= EMG_DEBOUNCE) { cur = lastRaw; streak = 0; }
    return true;
  }
  int state() const { return cur; }       // estado estable (con antirrebote)
  int raw()   const { return lastRaw; }   // última predicción cruda del modelo

private:
  Eloquent::ML::Port::RandomForest clf;
  float buf[EMG_WINDOW] = {0};
  int head = 0, count = 0, sinceLast = 0;
  int lastRaw = 0, streak = 0, cur = 0;
};

// ----------------------------- Paquete BLE (4 bytes, little-endian) -----------------------------
struct __attribute__((packed)) Paquete {
  uint16_t env_mV;    // promedio de la envolvente en el periodo (mV, calculado a partir de los volts)
  uint8_t  estado;    // 0 = reposo, 1 = contracción (con antirrebote)
  uint8_t  crudo;     // predicción cruda del modelo
};

EmgDetector detector;
QueueHandle_t cola;
volatile uint32_t muestrasContadas = 0;

BLEServer*         servidor = nullptr;
BLECharacteristic* caracteristica = nullptr;
volatile bool conectado = false;
bool estabaConectado = false;

class CallbacksServidor : public BLEServerCallbacks {
  void onConnect(BLEServer*) override    { conectado = true; }
  void onDisconnect(BLEServer*) override { conectado = false; }
};

static inline float leerVolts(int pin) {
#if VOLTS_MODO == 0
  return analogReadMilliVolts(pin) / 1000.0f;
#else
  return analogRead(pin) * 3.3f / 4095.0f;
#endif
}

static inline uint16_t aMilivolts(float volts) {
  float mv = volts * 1000.0f;
  if (mv < 0) mv = 0;
  if (mv > 65535) mv = 65535;
  return (uint16_t)(mv + 0.5f);
}

// Tarea de muestreo a 1 kHz (en el núcleo 1, con mayor prioridad que loop())
void tareaEMG(void*) {
  TickType_t t = xTaskGetTickCount();
  float sumEnv = 0;
  int n = 0;
  for (;;) {
    vTaskDelayUntil(&t, pdMS_TO_TICKS(1));
    float env = leerVolts(PIN_ENV);
    muestrasContadas++;

    detector.push(env);          // el modelo solo usa la ENVOLVENTE, como en el entrenamiento

    sumEnv += env;
    if (++n >= PERIODO_ENVIO_MS) {
      Paquete p;
      p.env_mV = aMilivolts(sumEnv / n);
      p.estado = (uint8_t)detector.state();
      p.crudo  = (uint8_t)detector.raw();
      xQueueSend(cola, &p, 0);   // si la cola está llena, se descarta (no bloquea el muestreo)
      sumEnv = 0; n = 0;
    }
  }
}

void iniciarBLE() {
  BLEDevice::init(NOMBRE_BLE);
  servidor = BLEDevice::createServer();
  servidor->setCallbacks(new CallbacksServidor());

  BLEService* servicio = servidor->createService(SERVICE_UUID);
  caracteristica = servicio->createCharacteristic(CHAR_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  caracteristica->addDescriptor(new BLE2902());
  servicio->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  analogSetPinAttenuation(PIN_ENV, ADC_11db);   // rango ~0–3.3 V; usa la misma atenuación con la que grabaste el dataset

  cola = xQueueCreate(16, sizeof(Paquete));
  iniciarBLE();
  xTaskCreatePinnedToCore(tareaEMG, "emg", 6144, NULL, 2, NULL, 1);
  Serial.println("MyoTurtle listo: abre la pagina en Bluefy y conecta.");
}

void loop() {
  // Re-anunciar cuando se desconecta el celular, para poder reconectar sin reiniciar el ESP32
  if (!conectado && estabaConectado) {
    delay(300);
    BLEDevice::startAdvertising();
  }
  estabaConectado = conectado;

  // Mandar por BLE los paquetes que dejó la tarea de muestreo
  Paquete p;
  while (xQueueReceive(cola, &p, 0) == pdTRUE) {
    if (conectado) {
      caracteristica->setValue((uint8_t*)&p, sizeof(p));
      caracteristica->notify();
    }
  }

  // Diagnóstico por Serial cada 5 s (las muestras por segundo deben ser ~1000)
  static uint32_t ultimo = 0;
  if (millis() - ultimo >= 5000) {
    uint32_t m = muestrasContadas; muestrasContadas = 0;
    Serial.printf("Muestras/s: %lu | estado: %s | BLE: %s\n",
                  (unsigned long)(m / 5), detector.state() ? "CONTRACCION" : "REPOSO",
                  conectado ? "conectado" : "esperando");
    ultimo = millis();
  }
  delay(2);
}
