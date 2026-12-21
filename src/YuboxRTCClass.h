#ifndef _YUBOX_RTC_CLASS_H_
#define _YUBOX_RTC_CLASS_H_

#include <Arduino.h>
#include <Wire.h>

/*
 YuboxRTC: administración de un chip RTC externo y de la confianza en la hora de sistema

 Esta biblioteca reúne el manejo de RTC que los proyectos YUBOX repetían en su sketch:
 - qué chip RTC se usa (DS3231, RV-3028-C7, RX8111CE, o ninguno),
 - tomar la hora del RTC al arrancar,
 - escribir al RTC cada vez que cambia la hora de sistema (NTP, GUI, aplicación),
 - y saber si la hora de sistema y la del RTC son de confianza.

 HORA CONFIRMADA
 Que time() devuelva una fecha reciente no garantiza que la hora sea correcta: al arrancar,
 YuboxNTPConf siempre deja una hora plausible (la mayor entre la de compilación, la última
 guardada en NVRAM y la del RTC), y un RTC que perdió su respaldo vuelve a parecer válido
 en cuanto se le escribe cualquier hora. La hora de sistema está CONFIRMADA cuando, desde el
 último arranque, la puso o la validó una fuente de confianza: NTP, la GUI, la aplicación
 (por ejemplo un downlink del servidor), o un RTC de confianza. La bandera vive en RAM: nace
 apagada en cada arranque.

 RTC DE CONFIANZA
 Un RTC es de confianza cuando no perdió su hora y además existe en NVRAM la marca de que su
 última escritura se hizo con hora confirmada. La marca se borra ANTES de escribirle una hora
 sin confirmar y se pone DESPUÉS de escribirle (y releer) una confirmada. Así un corte de
 energía a mitad de la operación nunca deja la marca puesta sobre una hora dudosa.

 USO
   #include "HAL_Config.h"        // o donde el proyecto defina USAR_RTC_xxx
   #include <YuboxRTCClass.h>

   void setup() {
     Wire.begin(SDA, SCL);
     yuboxRTCBegin(Wire);         // ANTES de yuboxSimpleSetup() / YuboxNTPConf.begin()
     ...
     yuboxSimpleSetup();
   }
   void loop() {
     YuboxRTC.update();           // o desde una tarea periódica, p.ej. cada segundo
   }

 El chip se elige con UNA de las macros USAR_RTC_DS3231, USAR_RTC_RV3028_C7 o
 USAR_RTC_RX8111CE, definida ANTES de incluir esta cabecera (o desde la línea de comando).
 Sin ninguna de ellas, o con USAR_RTC_NINGUNO, yuboxRTCBegin() inicia sin chip RTC: la
 biblioteca sólo lleva la cuenta de si la hora está confirmada. La biblioteca del chip elegido
 es la única dependencia adicional, y sólo para el proyecto que define la macro.

 Un proyecto que usa YuboxRTC NO debe consultar ni limpiar por su cuenta
 YuboxNTPConf.getLastTimeChangeReason(): lo hace YuboxRTC.update().

 Un proyecto que no llama a begin() no se ve afectado: update() no hace nada.
*/

// Una hora fuera de este rango nunca se acepta de un RTC ni se da por confirmada
#define YUBOX_RTC_MIN_PLAUSIBLE_TIME  1700000000UL    // 2023-11-14
#define YUBOX_RTC_MAX_PLAUSIBLE_TIME  4102444800UL    // 2100-01-01

// Interfaz que debe cumplir el controlador de un chip RTC
class YuboxRTCDriver
{
public:
  virtual ~YuboxRTCDriver() {}

  // Nombre del chip, para mensajes
  virtual const char * name(void) = 0;

  // Dirección I2C del chip. Se usa para probar su presencia antes de begin().
  virtual uint8_t i2cAddress(void) = 0;

  // Iniciar el chip sobre el bus indicado, que ya debe estar iniciado. FALSO si falla.
  virtual bool begin(TwoWire & wire) = 0;

  // VERDADERO si el chip reporta que perdió energía y su hora no es válida. Sólo tiene
  // sentido después de begin().
  virtual bool lostPower(void) = 0;

  // Leer y escribir la hora como timestamp UNIX (UTC). FALSO si la operación falla.
  virtual bool readUnixTime(uint32_t & t) = 0;
  virtual bool writeUnixTime(uint32_t t) = 0;

  // VERDADERO si el chip reporta que su respaldo de energía está bajo
  virtual bool batteryLow(void) { return false; }
};

typedef enum {
  YUBOX_TIMESRC_NONE = 0, // La hora no ha sido confirmada
  YUBOX_TIMESRC_RTC,      // RTC de confianza, al arrancar
  YUBOX_TIMESRC_NTP,      // Hora de red
  YUBOX_TIMESRC_GUI,      // Hora del navegador, puesta desde la interfaz web
  YUBOX_TIMESRC_APP       // La aplicación, vía confirmTime() o setConfirmedTime()
} YuboxRTC_TimeSource;

class YuboxRTCClass
{
private:
  static const char * _ns_nvram_yuboxframework_rtc;

  YuboxRTCDriver * _driver;
  bool _begun;
  bool _rtcPresent;       // El chip respondió y se inició
  bool _rtcLostTime;      // Al arrancar, el chip no tenía una hora utilizable

  // Hora que entregó el RTC al arrancar, para decidir en update() si queda confirmada
  bool _bootTimeFromRTC;
  uint32_t _bootRTCTime;
  uint32_t _bootRTCMillis;
  bool _bootEvaluated;

  // Estado de hora confirmada. Se puede modificar desde otra tarea vía confirmTime().
  volatile bool _confirmed;
  volatile YuboxRTC_TimeSource _source;
  const char * volatile _sourceLabel;

  // Copia en RAM de la marca de RTC de confianza: -1 sin leer, 0 sin marca, 1 con marca
  int8_t _trustMark;

  // Escritura pendiente al RTC
  bool _writePending;
  bool _rtcHasConfirmedTime;  // El RTC ya recibió hora confirmada en este arranque
  uint32_t _retryDelayMs;
  uint32_t _nextAttemptMs;

  bool _confirm(YuboxRTC_TimeSource src, const char * label);
  void _evaluateBootTime(void);
  bool _getTrustMark(void);
  bool _setTrustMark(bool trusted);
  bool _writeAndVerify(uint32_t t);
  void _scheduleWrite(void);

public:
  YuboxRTCClass(void);

  // Iniciar con un chip RTC. Se debe llamar con el bus I2C ya iniciado y ANTES de
  // YuboxNTPConf.begin() (o yuboxSimpleSetup()). Si el RTC tiene una hora utilizable,
  // se asigna como hora de sistema. Devuelve VERDADERO si el chip respondió.
  bool begin(YuboxRTCDriver & driver, TwoWire & wire = Wire);

  // Iniciar sin chip RTC: sólo se lleva la cuenta de si la hora está confirmada
  bool begin(void);

  // Llamar regularmente desde loop() o desde una tarea periódica, siempre desde la misma
  // tarea que usa el bus I2C del RTC, y sólo después de YuboxNTPConf.begin(). Aquí se
  // decide si la hora del RTC queda confirmada, se atienden los cambios de hora de NTP y
  // de la GUI, y se escribe al RTC.
  void update(void);

  // VERDADERO si hay un chip RTC funcionando
  bool hasRTC(void) { return _rtcPresent; }

  // VERDADERO si al arrancar el RTC no tenía una hora utilizable
  bool rtcLostTime(void) { return _rtcLostTime; }

  // VERDADERO si el RTC tiene la marca de haber sido escrito con hora confirmada
  bool isRTCTrusted(void);

  // VERDADERO si la hora de sistema fue confirmada desde el último arranque y sigue siendo
  // plausible
  bool isTimeConfirmed(void);

  // Fuente de la confirmación más reciente, y su nombre para mensajes
  YuboxRTC_TimeSource getTimeSource(void) { return _source; }
  const char * getTimeSourceName(void);

  // La aplicación declara que la hora ACTUAL de sistema viene de una fuente de confianza
  // (por ejemplo, la validó contra la hora de un servidor). Se debe llamar DESPUÉS de que
  // la hora quedó puesta. La etiqueta, opcional, debe ser una cadena constante: sólo se usa
  // en mensajes. Devuelve FALSO si la hora no es plausible. Se puede llamar desde cualquier
  // tarea: la escritura al RTC ocurre luego, en update().
  bool confirmTime(const char * label = NULL);

  // Asigna la hora de sistema al timestamp indicado, incluso hacia atrás, igual que
  // YuboxNTPConf.setSystemTime(t, true, true), y la da por confirmada. Devuelve FALSO si la
  // hora no quedó confirmada, por no haberse podido aplicar o por no ser plausible.
  bool setConfirmedTime(uint32_t t, const char * label = NULL);

  // Controlador de chip en uso, o NULL
  YuboxRTCDriver * getDriver(void) { return _driver; }
};

extern YuboxRTCClass YuboxRTC;

// ---------------------------------------------------------------------------------------
// Controladores de los chips soportados. Cada uno se compila únicamente si su macro está
// definida antes de incluir esta cabecera, de modo que un proyecto sólo necesita la
// biblioteca del chip que realmente usa.

#ifdef USAR_RTC_DS3231
#include <RTClib.h>

class YuboxRTCDriver_DS3231 : public YuboxRTCDriver
{
private:
  RTC_DS3231 _rtc;
public:
  const char * name(void) override { return "DS3231"; }
  uint8_t i2cAddress(void) override { return 0x68; }
  bool begin(TwoWire & wire) override { return _rtc.begin(&wire); }
  bool lostPower(void) override { return _rtc.lostPower(); }
  bool readUnixTime(uint32_t & t) override { t = _rtc.now().unixtime(); return true; }
  // adjust() no reporta resultado: la escritura se comprueba releyendo
  bool writeUnixTime(uint32_t t) override { _rtc.adjust(DateTime(t)); return true; }
  RTC_DS3231 & chip(void) { return _rtc; }
};
#endif

#ifdef USAR_RTC_RV3028_C7
#include <RV-3028-C7.h>

class YuboxRTCDriver_RV3028 : public YuboxRTCDriver
{
private:
  RV3028 _rtc;
public:
  const char * name(void) override { return "RV-3028-C7"; }
  uint8_t i2cAddress(void) override { return RV3028_ADDR; }
  bool begin(TwoWire & wire) override { return _rtc.begin(wire); }
  // La biblioteca del chip borra el aviso de encendido (PORF) dentro de begin(). La pérdida
  // de hora se detecta porque el contador UNIX vuelve a un valor no plausible.
  bool lostPower(void) override { return false; }
  // getUNIX() no reporta fallo de lectura: el valor se valida por rango
  bool readUnixTime(uint32_t & t) override { t = _rtc.getUNIX(); return true; }
  bool writeUnixTime(uint32_t t) override { return _rtc.setUNIX(t); }
  RV3028 & chip(void) { return _rtc; }
};
#endif

#ifdef USAR_RTC_RX8111CE
#include <RTC_RX8111CE.h>

class YuboxRTCDriver_RX8111CE : public YuboxRTCDriver
{
private:
  RTC_RX8111CE * _rtc;
  RTC_RX8111CE::BackupMode _mode;
public:
  // chargeByChip: VERDADERO sólo si el elemento de respaldo está conectado únicamente al pin
  // VBAT y debe cargarlo el propio chip (CHGEN=1). En la tarjeta YUBOX debe ser FALSO.
  YuboxRTCDriver_RX8111CE(bool chargeByChip = false)
    : _rtc(NULL), _mode(chargeByChip ? RTC_RX8111CE::BACKUP_SWITCH_CHARGE : RTC_RX8111CE::BACKUP_SWITCH_ONLY) {}
  const char * name(void) override { return "RX8111CE"; }
  uint8_t i2cAddress(void) override { return RTC_RX8111CE_I2C_ADDR; }
  bool begin(TwoWire & wire) override
  {
    // El chip recibe el bus en su constructor, así que el objeto se crea aquí
    if (_rtc == NULL) _rtc = new RTC_RX8111CE(wire);
    if (!_rtc->begin(_mode)) return false;
    log_i("RTC RX8111CE: flags de arranque 0x%02x", _rtc->getStartupFlags());
    return true;
  }
  // El chip reporta explícitamente (VLF) si hubo power-on reset o paro del oscilador
  bool lostPower(void) override { return (_rtc == NULL) || _rtc->lostPower(); }
  bool readUnixTime(uint32_t & t) override { return (_rtc != NULL) && _rtc->getUNIX(t); }
  bool writeUnixTime(uint32_t t) override { return (_rtc != NULL) && _rtc->setUNIX(t); }
  bool batteryLow(void) override { return (_rtc != NULL) && _rtc->isBatteryLow(); }
  RTC_RX8111CE * chip(void) { return _rtc; }
};
#endif

// Inicia YuboxRTC con el chip elegido por macro, o sin chip si no se definió ninguna. Es
// la forma recomendada de iniciar: el sketch queda igual para todas las variantes de
// hardware. Se debe llamar una sola vez.
static inline bool yuboxRTCBegin(TwoWire & wire = Wire)
{
#if defined(USAR_RTC_NINGUNO)
  (void)wire;
  return YuboxRTC.begin();
#elif defined(USAR_RTC_RX8111CE)
#ifdef RTC_RX8111CE_CARGA_POR_CHIP
  static YuboxRTCDriver_RX8111CE driver(true);
#else
  static YuboxRTCDriver_RX8111CE driver(false);
#endif
  return YuboxRTC.begin(driver, wire);
#elif defined(USAR_RTC_DS3231)
  static YuboxRTCDriver_DS3231 driver;
  return YuboxRTC.begin(driver, wire);
#elif defined(USAR_RTC_RV3028_C7)
  static YuboxRTCDriver_RV3028 driver;
  return YuboxRTC.begin(driver, wire);
#else
  (void)wire;
  return YuboxRTC.begin();
#endif
}

#endif
