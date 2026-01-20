#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>

// ---------- LCD ----------
LiquidCrystal_I2C lcd(0x27, 16, 2);   // cambia a 0x3F si tu LCD usa esa dirección

// ---------- DHT ----------
#define DHTPIN 5
#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);

// Cache y ritmo de lectura DHT (solo TEMPERATURA)
unsigned long lastDhtMs = 0;
const unsigned long DHT_INTERVAL_MS = 2500; // >= 2.5 s para DHT11
float lastT = NAN;
bool  dhtEverOk = false; // ← al menos una lectura válida

// ---------- Pines actuadores ----------
#define FAN_PIN  11
#define PUMP_PIN 8
#define LED_PIN  2

const bool FAN_ACTIVE_LOW  = true;   // pon false si tu relé del ventilador es activo HIGH
const bool PUMP_ACTIVE_LOW = true;   // pon false si tu relé de la bomba es activo HIGH
const bool LED_ACTIVE_LOW  = true;   // true si tu foco/relé se ENCIENDE con LOW

inline void fanOn()   { digitalWrite(FAN_PIN,  FAN_ACTIVE_LOW  ? LOW  : HIGH); }
inline void fanOff()  { digitalWrite(FAN_PIN,  FAN_ACTIVE_LOW  ? HIGH : LOW ); }
inline void pumpOn()  { digitalWrite(PUMP_PIN, PUMP_ACTIVE_LOW ? LOW  : HIGH); }
inline void pumpOff() { digitalWrite(PUMP_PIN, PUMP_ACTIVE_LOW ? HIGH : LOW ); }
inline void ledOn()   { digitalWrite(LED_PIN,  LED_ACTIVE_LOW  ? LOW  : HIGH); }
inline void ledOff()  { digitalWrite(LED_PIN,  LED_ACTIVE_LOW  ? HIGH : LOW ); }

// ---------- Sensor de suelo ----------
#define HUMEDAD_SUELO_D0 4   // LM393 típico: HIGH=seco, LOW=húmedo

// ---------- Umbrales con HISTÉRESIS ----------
const float TEMP_HIGH_ON  = 21.5;   // Ventilador ENCIENDE si T >= 21.5
const float TEMP_HIGH_OFF = 21.5;   // Ventilador APAGA   si T <= 21.5

const float TEMP_LOW_ON   = 21.0;   // Luz ENCIENDE si T <= 21.0
const float TEMP_LOW_OFF  = 21.5;   // Luz APAGA   si T >= 21.5

// ---------- Estabilización temporal (para cambios de modo) ----------
const unsigned long SOIL_STABLE_MS = 3000;  // suelo seco/húmedo estable 3 s
const unsigned long TEMP_STABLE_MS = 4000;  // temp alta/baja estable 4 s

// ---------- Máquina de estados (modos normales) ----------
enum Modo { MODO_IDLE, MODO_SUELO_SECO, MODO_TEMP_ALTA, MODO_TEMP_BAJA };
Modo modoActual = MODO_IDLE;
Modo modoPropuesto = MODO_IDLE;
unsigned long tCambioPropuesto = 0;

// ---------- Ciclo de riego por pulso ----------
const unsigned long PUMP_PULSE_MS      = 3000;  // Bomba ON 3 s
const unsigned long POST_PUMP_WAIT_MS  = 3000;  // Espera 3 s antes de re-evaluar
enum PumpCycle { PC_IDLE, PC_PUMPING, PC_WAIT };
PumpCycle pumpCycle = PC_IDLE;
unsigned long pumpCycleStart = 0;

// ---------- Prototipos ----------
void aplicarModo(Modo m);
Modo evaluarCondicionCruda(float t, bool dhtOk, bool sueloSeco);

// ---------- Funciones ----------
void aplicarModo(Modo m) {
  switch (m) {
    case MODO_SUELO_SECO:   // Bomba ON, Fan OFF, Luz OFF
      pumpOn();  fanOff(); ledOff();
      break;
    case MODO_TEMP_ALTA:    // Fan ON, Bomba OFF, Luz OFF
      pumpOff(); fanOn();  ledOff();
      break;
    case MODO_TEMP_BAJA:    // Luz ON, Fan OFF, Bomba OFF
      pumpOff(); fanOff(); ledOn();
      break;
    default:                // Todo OFF
      pumpOff(); fanOff(); ledOff();
      break;
  }
}

Modo evaluarCondicionCruda(float t, bool dhtOk, bool sueloSeco) {
  // Prioridad normal: suelo seco > temp alta > temp baja > idle
  if (sueloSeco) return MODO_SUELO_SECO;

  if (dhtOk) {
    // Histéresis en función del estado actual
    bool fanShouldOn = ( (modoActual == MODO_TEMP_ALTA && t > TEMP_HIGH_OFF) || (t >= TEMP_HIGH_ON) );
    bool ledShouldOn = ( (modoActual == MODO_TEMP_BAJA && t < TEMP_LOW_OFF)  || (t <= TEMP_LOW_ON)  );

    if (fanShouldOn) return MODO_TEMP_ALTA;
    if (ledShouldOn) return MODO_TEMP_BAJA;
  }

  return MODO_IDLE;
}

void setup() {
  Serial.begin(9600);
  lcd.init(); lcd.backlight();
  dht.begin();

  pinMode(FAN_PIN, OUTPUT);
  pinMode(PUMP_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  pinMode(HUMEDAD_SUELO_D0, INPUT);

  // Todo OFF al inicio
  fanOff(); pumpOff(); ledOff();
}

void loop() {
  unsigned long now = millis();

  // ----- Suelo -----
  int sueloRaw = digitalRead(HUMEDAD_SUELO_D0);   // HIGH=seco, LOW=húmedo
  bool sueloSeco = (sueloRaw == HIGH);
  bool sueloHumedo = !sueloSeco;

  // ----- DHT (leer cada 2.5 s y cachear) -----
  bool dhtOk = false;
  float tShow = lastT;

  if (now - lastDhtMs >= DHT_INTERVAL_MS) {
    lastDhtMs = now;

    // pequeños reintentos para robustez
    float t = NAN;
    for (int i = 0; i < 3; i++) {
      t = dht.readTemperature();
      if (!isnan(t)) break;
      delay(80);
    }

    if (!isnan(t)) {
      lastT = t;
      dhtEverOk = true; // ← ya tenemos al menos una lectura válida
    }
  }

  dhtOk = dhtEverOk && (!isnan(lastT));
  tShow = lastT;

  // ----- Gestión del ciclo de riego por pulso -----
  // Si estamos en reposo y el suelo está seco, disparamos un pulso de 3 s.
  if (pumpCycle == PC_IDLE && sueloSeco) {
    pumpCycle = PC_PUMPING;
    pumpCycleStart = now;
    pumpOn();          // prioridad total a la bomba durante el pulso
    fanOff();
    ledOff();
  }

  // Si estamos bombeando, cortamos a los 3 s y pasamos a la espera de 3 s
  if (pumpCycle == PC_PUMPING) {
    if (now - pumpCycleStart >= PUMP_PULSE_MS) {
      pumpOff();
      pumpCycle = PC_WAIT;
      pumpCycleStart = now;
    }
  }

  // Si estamos en espera post-bombeo, cuando cumpla 3 s volvemos a IDLE (re-evaluará en la próxima iteración)
  if (pumpCycle == PC_WAIT) {
    if (now - pumpCycleStart >= POST_PUMP_WAIT_MS) {
      pumpCycle = PC_IDLE;
    }
  }

  // ----- Lógica de modos (solo si NO estamos en pulso de bomba) -----
  if (pumpCycle == PC_IDLE) {
    // Propuesta de modo según condiciones crudas
    Modo mCrudo = dhtEverOk ? evaluarCondicionCruda(tShow, dhtOk, sueloSeco)
                            : (sueloSeco ? MODO_SUELO_SECO : MODO_IDLE);

    // Estabilidad por tiempo
    if (mCrudo != modoPropuesto) {
      modoPropuesto = mCrudo;
      tCambioPropuesto = now;
    } else {
      unsigned long ventana = (mCrudo == MODO_SUELO_SECO) ? SOIL_STABLE_MS :
                              (mCrudo == MODO_TEMP_ALTA || mCrudo == MODO_TEMP_BAJA) ? TEMP_STABLE_MS : 1500UL;

      if ((modoActual != mCrudo) && (now - tCambioPropuesto >= ventana)) {
        modoActual = mCrudo;
        aplicarModo(modoActual);
      }
    }
  } else {
    // Durante el PULSO de bomba mantenemos el control manual (ya impuesto arriba)
  }

  // ----- Serial debug -----
  Serial.print("T: "); Serial.print(dhtOk ? tShow : -1);
  Serial.print(" C | Suelo: "); Serial.print(sueloSeco ? "Seco" : "Humedo");
  Serial.print(" | PumpCycle: ");
  if (pumpCycle == PC_IDLE) Serial.print("IDLE");
  else if (pumpCycle == PC_PUMPING) Serial.print("AGUA");
  else Serial.print("WAIT");
  Serial.print(" | Modo: ");
  switch (modoActual) {
    case MODO_SUELO_SECO: Serial.print("SUELO"); break;
    case MODO_TEMP_ALTA:  Serial.print("T_ALTA"); break;
    case MODO_TEMP_BAJA:  Serial.print("T_BAJA"); break;
    default:              Serial.print(".."); break;
  }
  Serial.println();

  // ----- LCD -----
  lcd.clear();
  // Línea 1: T + estado de suelo (Si/No)
  lcd.setCursor(0, 0);
  if (!dhtEverOk) {
    lcd.print("Esperando DHT...");
  } else {
    lcd.print("T:"); lcd.print(tShow, 1); lcd.print((char)223); lcd.print("C ");
    lcd.print("H:"); lcd.print(sueloHumedo ? "Si" : "No");
  }

  // Línea 2: Estados de actuadores
  bool pumpState = (pumpCycle == PC_PUMPING) ? true  : (modoActual == MODO_SUELO_SECO);
  bool fanState  = (pumpCycle == PC_PUMPING) ? false : (modoActual == MODO_TEMP_ALTA);
  bool ledState  = (pumpCycle == PC_PUMPING) ? false : (modoActual == MODO_TEMP_BAJA);

  lcd.setCursor(0, 1);
  lcd.print("B:"); lcd.print(pumpState ? "ON " : "OFF");
  lcd.print(" F:"); lcd.print(fanState ? "ON " : "OFF");
  lcd.print(" L:"); lcd.print(ledState ? "ON" : "OFF");

  delay(120); // pequeña pausa; el ritmo real lo marcan DHT_INTERVAL_MS y los timers
}
