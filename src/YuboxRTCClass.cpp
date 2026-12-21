#include <Arduino.h>
#include <Preferences.h>
#include <Wire.h>
#include <time.h>

#include "YuboxNTPConfigClass.h"
#include "YuboxRTCClass.h"

const char * YuboxRTCClass::_ns_nvram_yuboxframework_rtc = "YUBOX/RTC";

// Clave de la marca de RTC escrito con hora confirmada
static const char * _key_rtc_trusted = "trusted";

// Diferencia máxima tolerada, en segundos, al comparar dos lecturas de hora que deberían
// coincidir (relectura del RTC recién escrito, hora de sistema contra la del RTC)
#define YUBOX_RTC_TOLERANCIA_SEG 2

// Espera entre reintentos de escritura al RTC: se duplica en cada fallo hasta el máximo
#define YUBOX_RTC_REINTENTO_MIN_MS    1000UL
#define YUBOX_RTC_REINTENTO_MAX_MS    300000UL

static bool _horaPlausible(uint32_t t)
{
  return (t >= YUBOX_RTC_MIN_PLAUSIBLE_TIME && t < YUBOX_RTC_MAX_PLAUSIBLE_TIME);
}

YuboxRTCClass::YuboxRTCClass(void)
{
  _driver = NULL;
  _begun = false;
  _rtcPresent = false;
  _rtcLostTime = false;
  _bootTimeFromRTC = false;
  _bootRTCTime = 0;
  _bootRTCMillis = 0;
  _bootEvaluated = false;
  _confirmed = false;
  _source = YUBOX_TIMESRC_NONE;
  _sourceLabel = NULL;
  _trustMark = -1;
  _writePending = false;
  _rtcHasConfirmedTime = false;
  _retryDelayMs = YUBOX_RTC_REINTENTO_MIN_MS;
  _nextAttemptMs = 0;
}

bool YuboxRTCClass::begin(void)
{
  _begun = true;
  _driver = NULL;
  _rtcPresent = false;
  log_i("YuboxRTC iniciado sin chip RTC");
  return true;
}

bool YuboxRTCClass::begin(YuboxRTCDriver & driver, TwoWire & wire)
{
  _begun = true;
  _driver = &driver;
  _rtcPresent = false;

  // Verificar si el chip está presente antes de intentar iniciarlo
  wire.beginTransmission(driver.i2cAddress());
  auto r = wire.endTransmission();
  if (r != 0) {
    log_w("No se encuentra RTC %s en dirección I2C 0x%02x, error %u", driver.name(), driver.i2cAddress(), r);
  } else {
    _rtcPresent = driver.begin(wire);
    if (!_rtcPresent) log_w("RTC %s presente pero falla su inicialización", driver.name());
  }
  if (!_rtcPresent) {
    log_w("no se dispone de RTC! Se continúa sin hora de RTC.");
    return false;
  }
  log_i("RTC %s detectado correctamente...", driver.name());

  uint32_t rtc_now = 0;
  bool lecturaOk = driver.readUnixTime(rtc_now);
  if (driver.lostPower() || !lecturaOk || !_horaPlausible(rtc_now)) {
    _rtcLostTime = true;
    log_i("RTC %s perdió energía, primer arranque u hora no plausible (%u), se ajusta...", driver.name(), rtc_now);

    // La hora que se escribe a continuación no está confirmada: el RTC deja de ser de
    // confianza. Si la marca no se puede borrar, no se toca el RTC.
    if (_setTrustMark(false)) {
      // Un reinicio sin corte de energía puede haber preservado la hora de sistema y se
      // aprovecha. De lo contrario se usa la fecha de compilación.
      time_t t = time(NULL);
      if (t <= 1000000000) t = YuboxNTPConf.getSketchCompileTimestamp();
      if (!driver.writeUnixTime(t)) log_e("RTC %s: fallo al escribir fecha y hora inicial", driver.name());
    }
  } else {
    // La hora del RTC pasa a ser la hora de sistema, hasta recibir otra fuente. Si queda
    // o no como hora confirmada se decide en update(), con YuboxNTPConf ya iniciado.
    YuboxNTPConf.setRTCHint(rtc_now);
    YuboxNTPConf.setSystemTime(rtc_now, true, true);
    _bootTimeFromRTC = true;
    _bootRTCTime = rtc_now;
    _bootRTCMillis = millis();
  }
  if (driver.batteryLow()) log_w("RTC %s reporta respaldo de energía bajo", driver.name());

  return true;
}

// Decide si la hora que entregó el RTC al arrancar queda como hora confirmada. Requiere
// que el RTC sea de confianza y que la hora de sistema siga siendo la del RTC: al iniciar,
// YuboxNTPConf elige la mayor entre varias fuentes, y si ganó otra (compilación, NVRAM)
// la hora vigente ya no es la del RTC.
void YuboxRTCClass::_evaluateBootTime(void)
{
  if (_confirmed) return;   // Otra fuente ya confirmó la hora

  if (!_bootTimeFromRTC) {
    log_w("hora SIN CONFIRMAR al arranque: no hay RTC o el RTC perdió su hora");
    return;
  }
  if (!_getTrustMark()) {
    log_w("hora SIN CONFIRMAR al arranque: el RTC no tiene la marca de haber sido escrito con hora confirmada");
    return;
  }

  uint32_t esperado = _bootRTCTime + (millis() - _bootRTCMillis) / 1000;
  long dif = (long)time(NULL) - (long)esperado;
  if (dif < -YUBOX_RTC_TOLERANCIA_SEG || dif > YUBOX_RTC_TOLERANCIA_SEG) {
    log_w("hora SIN CONFIRMAR al arranque: la hora de sistema difiere %ld s de la del RTC", dif);
    return;
  }
  _confirm(YUBOX_TIMESRC_RTC, NULL);
}

void YuboxRTCClass::update(void)
{
  if (!_begun) return;

  if (!_bootEvaluated) {
    _bootEvaluated = true;
    _evaluateBootTime();
  }

  // NTP y la GUI ponen la hora dentro de YuboxNTPConf: aquí es donde se detecta. La
  // aplicación confirma su hora con confirmTime() o setConfirmedTime().
  auto tch_reason = YuboxNTPConf.getLastTimeChangeReason();
  if (tch_reason != TIMECHANGE_NONE) {
    YuboxNTPConf.clearLastTimeChangeReason();
    if (tch_reason == TIMECHANGE_NTP)  _confirm(YUBOX_TIMESRC_NTP, NULL);
    if (tch_reason == TIMECHANGE_POST) _confirm(YUBOX_TIMESRC_GUI, NULL);
    log_d("cambio de hora de sistema, razón=%u", tch_reason);
    _scheduleWrite();
  }

  if (!_rtcPresent) {
    _writePending = false;
    return;
  }

  // Además de cada cambio de hora, se escribe al RTC la primera vez que la hora queda
  // confirmada: la aplicación puede confirmarla sin cambiarla.
  bool confirmada = isTimeConfirmed();
  if (confirmada && !_rtcHasConfirmedTime && !_writePending) _scheduleWrite();

  if (!_writePending) return;
  if ((int32_t)(millis() - _nextAttemptMs) < 0) return;

  bool ok;
  uint32_t t = time(NULL);
  if (confirmada) {
    // La marca se pone DESPUÉS de escribir y releer
    ok = _writeAndVerify(t);
    if (ok) {
      _rtcHasConfirmedTime = true;
      _setTrustMark(true);
    } else {
      _setTrustMark(false);
    }
  } else {
    // La marca se borra ANTES de escribir una hora sin confirmar. Si no se puede borrar,
    // no se toca el RTC y se reintenta más tarde.
    ok = _setTrustMark(false) && _writeAndVerify(t);
  }

  if (ok) {
    _writePending = false;
    log_d("RTC %s actualizado a %u, hora %s", _driver->name(), t, confirmada ? "confirmada" : "SIN confirmar");
  } else {
    log_e("RTC %s: no se pudo actualizar, se reintenta en %u ms", _driver->name(), _retryDelayMs);
    _nextAttemptMs = millis() + _retryDelayMs;
    _retryDelayMs *= 2;
    if (_retryDelayMs > YUBOX_RTC_REINTENTO_MAX_MS) _retryDelayMs = YUBOX_RTC_REINTENTO_MAX_MS;
  }
}

void YuboxRTCClass::_scheduleWrite(void)
{
  _writePending = true;
  _retryDelayMs = YUBOX_RTC_REINTENTO_MIN_MS;
  _nextAttemptMs = millis();
}

// Escribe la hora al RTC y la vuelve a leer para comprobar que quedó
bool YuboxRTCClass::_writeAndVerify(uint32_t t)
{
  if (!_driver->writeUnixTime(t)) {
    log_e("RTC %s: fallo al escribir timestamp %u", _driver->name(), t);
    return false;
  }

  uint32_t leido = 0;
  if (!_driver->readUnixTime(leido)) {
    log_e("RTC %s: no se puede leer de vuelta el timestamp escrito", _driver->name());
    return false;
  }
  if (leido < t || leido > t + YUBOX_RTC_TOLERANCIA_SEG) {
    log_e("RTC %s: se escribió %u pero la relectura devuelve %u", _driver->name(), t, leido);
    return false;
  }
  return true;
}

bool YuboxRTCClass::_getTrustMark(void)
{
  if (_trustMark < 0) {
    // Se abre en modo escritura para que el espacio de nombres se cree si no existe
    Preferences nvram;
    if (!nvram.begin(_ns_nvram_yuboxframework_rtc, false)) {
      log_e("no se puede abrir NVRAM para la marca de RTC, se asume RTC sin confianza");
      return false;
    }
    _trustMark = (nvram.isKey(_key_rtc_trusted) && nvram.getBool(_key_rtc_trusted, false)) ? 1 : 0;
    nvram.end();
  }
  return (_trustMark > 0);
}

// Guarda la marca sólo si cambia. Devuelve FALSO si no se pudo guardar.
bool YuboxRTCClass::_setTrustMark(bool trusted)
{
  if (_getTrustMark() == trusted && _trustMark >= 0) return true;

  Preferences nvram;
  if (!nvram.begin(_ns_nvram_yuboxframework_rtc, false) || !nvram.putBool(_key_rtc_trusted, trusted)) {
    // Sin poder escribir no se sabe qué quedó guardado: se volverá a leer de NVRAM
    log_e("no se puede guardar en NVRAM la marca de RTC (%s)", trusted ? "de confianza" : "sin confianza");
    _trustMark = -1;
    return false;
  }
  nvram.end();
  _trustMark = trusted ? 1 : 0;
  log_i("RTC marcado como %s", trusted ? "DE CONFIANZA (escrito con hora confirmada)" : "SIN CONFIANZA (hora sin confirmar)");
  return true;
}

bool YuboxRTCClass::isRTCTrusted(void)
{
  return _rtcPresent && _getTrustMark();
}

bool YuboxRTCClass::isTimeConfirmed(void)
{
  // Una fuente de confianza también puede poner una hora absurda (p. ej. la GUI desde un
  // navegador con el reloj mal): mientras la hora no sea plausible, no cuenta como confirmada.
  return _confirmed && _horaPlausible((uint32_t)time(NULL));
}

const char * YuboxRTCClass::getTimeSourceName(void)
{
  switch (_source) {
  case YUBOX_TIMESRC_RTC: return "RTC";
  case YUBOX_TIMESRC_NTP: return "NTP";
  case YUBOX_TIMESRC_GUI: return "GUI";
  case YUBOX_TIMESRC_APP: { const char * l = _sourceLabel; return (l != NULL) ? l : "aplicación"; }
  default:                return "ninguna";
  }
}

bool YuboxRTCClass::_confirm(YuboxRTC_TimeSource src, const char * label)
{
  time_t ahora = time(NULL);
  bool primera = !_confirmed;
  bool cambiaFuente = (src != _source || label != _sourceLabel);

  // Se anota la fuente antes de validar para que el mensaje de rechazo la nombre
  YuboxRTC_TimeSource fuentePrevia = _source;
  const char * etiquetaPrevia = _sourceLabel;
  _sourceLabel = label;
  _source = src;

  if (!_horaPlausible((uint32_t)ahora)) {
    log_w("hora de sistema %ld no es plausible, NO se confirma (fuente: %s)", (long)ahora, getTimeSourceName());
    _sourceLabel = etiquetaPrevia;
    _source = fuentePrevia;
    return false;
  }
  _confirmed = true;

  if (primera) {
    struct tm tm;
    char buf[24];
    gmtime_r(&ahora, &tm);
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tm);
    log_i("HORA CONFIRMADA por %s: %s UTC (%ld)", getTimeSourceName(), buf, (long)ahora);
  } else if (cambiaFuente) {
    log_d("hora confirmada otra vez, ahora por %s (%ld)", getTimeSourceName(), (long)ahora);
  }
  return true;
}

bool YuboxRTCClass::confirmTime(const char * label)
{
  return _confirm(YUBOX_TIMESRC_APP, label);
}

bool YuboxRTCClass::setConfirmedTime(uint32_t t, const char * label)
{
  // La hora se asigna siempre, igual que con YuboxNTPConf.setSystemTime(t, true, true).
  // Lo que se condiciona abajo es darla por confirmada.
  YuboxNTPConf.setSystemTime(t, true, true);

  // Sólo queda confirmada si en efecto se aplicó
  long dif = (long)time(NULL) - (long)t;
  if (dif < 0 || dif > YUBOX_RTC_TOLERANCIA_SEG) {
    log_w("no se pudo asignar timestamp %u como hora de sistema (diferencia %ld s)", t, dif);
    return false;
  }
  return _confirm(YUBOX_TIMESRC_APP, label);
}

YuboxRTCClass YuboxRTC;
