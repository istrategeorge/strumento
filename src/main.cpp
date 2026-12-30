#include <M5Unified.h>
#include "config.h"
#include "storage.h"
#include "lm_crypto.h"
#include "lm_cloud.h"
#include "lm_ble.h"
#include "ui.h"
#include "shotlog.h"
#include "ota.h"
#include <sys/time.h>
#include <time.h>

static TaskHandle_t g_cloudTask;

// No internet → no NTP. Seed the system clock from the Core2's battery-backed
// RTC (kept in UTC; lmcloud writes it after every NTP sync), and apply the
// saved time zone now rather than when WiFi comes up.
static void clockFromRtc() {
  if (M5.Rtc.isEnabled()) {
    m5::rtc_datetime_t dt;
    if (M5.Rtc.getDateTime(&dt) && dt.date.year >= 2024) {
      setenv("TZ", "UTC0", 1); tzset();
      struct tm t = {};
      t.tm_year = dt.date.year - 1900; t.tm_mon = dt.date.month - 1; t.tm_mday = dt.date.date;
      t.tm_hour = dt.time.hours; t.tm_min = dt.time.minutes; t.tm_sec = dt.time.seconds;
      struct timeval tv = { mktime(&t), 0 };
      settimeofday(&tv, nullptr);
      Serial.printf("[time] clock from RTC: %04d-%02d-%02d %02d:%02d UTC\n", dt.date.year,
                    dt.date.month, dt.date.date, dt.time.hours, dt.time.minutes);
    } else {
      Serial.println("[time] RTC not set yet — waiting for NTP");
    }
  }
  setenv("TZ", cfg::timeZoneChoice(settings.timeZoneIndex).posix, 1); tzset();
}
static void cloudTask(void*) {
  lmcloud::begin();
  for (;;) { lmcloud::loop(); vTaskDelay(pdMS_TO_TICKS(10)); }
}

void setup() {
  auto c = M5.config();
  c.internal_spk    = true;
  c.serial_baudrate = 115200;
  M5.begin(c);

  settings.load();
  clockFromRtc();
  ui::begin();
  if (settings.wifiSsid.isEmpty() || settings.lmUser.isEmpty()) {
    ui::forceSetup();                       // first boot — straight to credentials
  } else {
    ui::splash("waking up …");
  }

  if (!lmcrypto::init()) { ui::splash("crypto init failed"); delay(3000); }
  // Network/cloud on core 0; UI/touch stays on core 1 (Arduino loop).
  lmble::begin();                           // waits for the cloud to hand it the BLE key
  xTaskCreatePinnedToCore(cloudTask, "lmcloud", 12*1024, nullptr, 2, &g_cloudTask, 0);
}

void loop() {
  // serial debug shell: '0'..'3' force screen ('1'→brewing@24.7s), 's' screenshot,
  // 'b' arm backflush (same as tapping START), 't<grams>' set the target yield
  // (as the Dial-In app does), 'g<setting>' set the grind base (likewise), '9' grind
  // picker, 'k' bag picker, 'u' check for / install a firmware update
  while (Serial.available()) {
    int c=Serial.read();
    if (c=='t') { shotlog::setTarget(Serial.parseFloat()); continue; }
    if (c=='u') { ota::request(); continue; }
    if (c=='g') { shotlog::setGrindBase(Serial.parseFloat()); continue; }
    if (c>='0'&&c<='9') ui::debugScreen(c-'0', c=='1'?24.7f:0);
    else if (c=='k') ui::debugScreen(10,0);
    else if (c=='d'||c=='l') ui::setDark(c=='d');
    else if (c=='b') lmcloud::startBackflush();
    else if (c=='s') { vTaskSuspend(g_cloudTask); ui::screenshot(); vTaskResume(g_cloudTask); }
  }
  ui::tick();
  lmcloud::uiTick();
  delay(5);
}
