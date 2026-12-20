// santra UNO firmware — standby terima JSON dari STB via Serial 9600.
// Protokol (1 baris JSON + \n, 9600 baud):
//   STB -> UNO : {"cmd":"oled","lines":["a","b","c","d"]}  tampil 4 baris
//   STB -> UNO : {"cmd":"clock","text":"12:34","dur":10}   jam besar 10 dtk
//   STB -> UNO : {"cmd":"clockAlways","on":1,"epoch":1710000000} jam terus self-tick + tanggal WIB
//   STB -> UNO : {"cmd":"sync","epoch":1710000000}         sync epoch UTC
//   STB -> UNO : {"cmd":"relay","id":"lamp","on":1}
//   STB -> UNO : {"cmd":"reset"}  soft reset (tombol Reset UNO di web, tanpa cabut kabel)
// Splash boot = "santra." (bukan random).
// Anti burn-in: micro-shift 2px tiap refresh + jam digit selalu beda.
// Libs: U8g2 saja. JSON diparse jsonmini.h (parser datar sendiri) — hemat
// ~5,9 KB flash dari 32 KB. Uji parser: gcc -o /tmp/pt parser_test.c && /tmp/pt

#include <U8g2lib.h>
#include "jsonmini.h"
#include <Wire.h>
#include <avr/wdt.h>
#include <EEPROM.h>

#define EE_MAGIC 0xA5 // byte 0 = magic, 1 = lamp, 2 = fan (simpan state relay antar reset)

U8G2_SSD1306_128X64_NONAME_1_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

String lines[4] = {"santra.", "pantau & kontrol", "menunggu STB...", ""};
bool lampOn = false;
bool fanOn = false;
unsigned long clockRestoreAt = 0;
uint8_t burnShift = 0; // 0/2 px micro-shift anti burn-in

// --- software RTC + optional DS3231 ---
bool hasRTC = false;
bool clockAlwaysMode = false;
uint32_t softEpoch = 0;
unsigned long softMillis = 0;
uint32_t lastMinute = 0xFFFFFFFF;

static uint8_t bcd2dec(uint8_t v){ return (v>>4)*10 + (v & 0x0F); }
static uint8_t dec2bcd(uint8_t v){ return ((v/10)<<4)|(v%10); }
bool rtcProbe(){ Wire.beginTransmission(0x68); return Wire.endTransmission()==0; }
void rtcSet(uint32_t epoch){
  uint32_t s = epoch % 60; uint32_t m = (epoch/60)%60; uint32_t h = (epoch/3600)%24;
  Wire.beginTransmission(0x68);
  Wire.write(0x00);
  Wire.write(dec2bcd(s)); Wire.write(dec2bcd(m)); Wire.write(dec2bcd(h));
  Wire.write(1); Wire.write(dec2bcd(1)); Wire.write(dec2bcd(1)); Wire.write(dec2bcd(24));
  Wire.endTransmission();
}
uint32_t rtcGet(){
  Wire.beginTransmission(0x68); Wire.write(0x00); Wire.endTransmission();
  Wire.requestFrom((int)0x68, 3);
  if(Wire.available()<3) return 0;
  uint8_t ss=bcd2dec(Wire.read() & 0x7F);
  uint8_t mm=bcd2dec(Wire.read());
  uint8_t hh=bcd2dec(Wire.read() & 0x3F);
  if(softEpoch==0) return hh*3600UL + mm*60UL + ss;
  uint32_t days = softEpoch / 86400UL;
  return days*86400UL + hh*3600UL + mm*60UL + ss;
}
uint32_t nowEpoch(){
  if(hasRTC){ uint32_t r = rtcGet(); if(r) return r; }
  if(softEpoch) return softEpoch + (millis() - softMillis)/1000UL;
  return 0;
}
void syncTime(uint32_t epoch){ softEpoch = epoch; softMillis = millis(); if(hasRTC) rtcSet(epoch); }

// Simpan state relay ke EEPROM — reset (WDT/brownout) tidak lagi mematikan
// beban diam-diam. EEPROM.update() hanya menulis byte yang beda (~100k
// siklus/byte), aman untuk toggle harian; magic byte jaga EEPROM kosong
// (0xFF) tidak terbaca sebagai "semua ON".
void persistRelay(){
  EEPROM.update(0, EE_MAGIC);
  EEPROM.update(1, lampOn ? 1 : 0);
  EEPROM.update(2, fanOn ? 1 : 0);
}

void showSplash(){
  u8g2.firstPage();
  do {
    u8g2.setFont(u8g2_font_logisoso22_tr);
    const char *t="santra.";
    uint8_t w=u8g2.getStrWidth(t);
    u8g2.drawStr((128-w)/2, 32, t);
    u8g2.setFont(u8g2_font_6x10_tr);
    const char *s="pantau & kontrol";
    w=u8g2.getStrWidth(s);
    u8g2.drawStr((128-w)/2, 48, s);
  } while(u8g2.nextPage());
}
void showLines() {
  burnShift ^= 2; // toggle 0/2 px
  u8g2.firstPage();
  do {
    u8g2.setFont(u8g2_font_ncenB08_tr);
    for (uint8_t i = 0; i < 4; i++) {
      u8g2.drawStr(burnShift, 12 + i * 14, lines[i].c_str());
    }
  } while (u8g2.nextPage());
}
void showClock(const char *t) {
  burnShift ^= 2;
  u8g2.firstPage();
  do {
    u8g2.setFont(u8g2_font_logisoso32_tr);
    uint8_t w = u8g2.getStrWidth(t);
    uint8_t x = w < 128 ? (128 - w) / 2 + burnShift : burnShift;
    if(x>4) x-=1;
    u8g2.drawStr(x, 44, t);
  } while (u8g2.nextPage());
}
void showClockFromEpoch(uint32_t epochUTC){
  uint32_t wib = epochUTC + 7*3600UL;
  uint32_t days = wib / 86400UL;
  uint32_t sod = wib % 86400UL;
  uint8_t hh24 = sod / 3600;
  uint8_t mm = (sod % 3600) / 60;
  bool isPM = hh24 >= 12;
  uint8_t hh12 = hh24 % 12; if(hh12==0) hh12=12;
  char tbuf[6]; snprintf(tbuf,sizeof(tbuf),"%02u:%02u",hh12,mm);
  const char *ap = isPM ? "PM" : "AM";
  // civil date from days (Howard Hinnant)
  long z = (long)days + 719468;
  long era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = (unsigned)(z - era * 146097);
  unsigned yoe = (doe - doe/1460 + doe/36524 - doe/146096) / 365;
  int y = (int)(yoe + era * 400);
  unsigned doy = doe - (365*yoe + yoe/4 - yoe/100);
  unsigned mp = (5*doy + 2)/153;
  unsigned d = doy - (153*mp+2)/5 + 1;
  unsigned mo = mp + (mp < 10 ? 3 : -9);
  y += (mo <= 2);
  int wday = (days + 4) % 7; // 0=Min
  const char *wname[7]={"Ming","Sen","Sel","Rab","Kam","Jum","Sab"};
  const char *mname[12]={"Jan","Feb","Mar","Apr","Mei","Jun","Jul","Agu","Sep","Okt","Nov","Des"};
  char dbuf[24]; snprintf(dbuf,sizeof(dbuf),"%s %02u %s %d",wname[wday],(unsigned)d,mname[mo-1],y);
  burnShift ^= 2;
  u8g2.firstPage();
  do {
    // jam besar di atas
    u8g2.setFont(u8g2_font_logisoso32_tr);
    uint8_t tw = u8g2.getStrWidth(tbuf);
    int8_t tx = (128 - (int)tw - 14) / 2 + burnShift; // sisakan ruang AM/PM 14px
    if(tx < 0) tx = burnShift;
    u8g2.drawStr(tx, 36, tbuf);
    // AM/PM kecil di kanan jam
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(tx + tw + 3, 28, ap);
    // tanggal di bawah
    u8g2.setFont(u8g2_font_6x10_tr);
    uint8_t dw = u8g2.getStrWidth(dbuf);
    u8g2.drawStr((128 - dw)/2 + burnShift, 60, dbuf);
  } while(u8g2.nextPage());
}

void setup() {
  // WDT dulu dimatikan sebelum apa pun: kalau MCU baru direset WDT, flag MCUSR
  // masih set dan watchdog masih hidup → boot berikutnya reset lagi (loop).
  MCUSR = 0;
  wdt_disable();
  Serial.begin(9600);
  // Pulihkan state relay dari EEPROM SEBELUM pin dihidupkan — reset tidak
  // lagi memaksa relay OFF. EEPROM kosong (magic tak cocok) = OFF semua.
  if (EEPROM.read(0) == EE_MAGIC) {
    lampOn = EEPROM.read(1) != 0;
    fanOn  = EEPROM.read(2) != 0;
  }
  pinMode(7, OUTPUT); digitalWrite(7, lampOn ? LOW : HIGH); // relay CH1 active LOW
  pinMode(8, OUTPUT); digitalWrite(8, fanOn ? LOW : HIGH);  // relay CH2 active LOW
  pinMode(13, OUTPUT); digitalWrite(13, lampOn ? HIGH : LOW);
  // Baris boot: biar tiap reset UNO terlihat di log STB (sebelumnya tak
  // terlihat sama sekali — cuma ketahuan dari pong menyimpang). Field
  // "ack":"boot" membuat serialReadLoop meneruskannya ke kanal ack.
  Serial.print(F("{\"ack\":\"boot\",\"on\":1,\"lamp\":"));
  Serial.print(lampOn ? 1 : 0);
  Serial.print(F(",\"fan\":"));
  Serial.print(fanOn ? 1 : 0);
  Serial.println(F("}"));
  Wire.begin();
  // Batas waktu I2C: bus nyangkut / OLED lepas bikin endTransmission & u8g2
  // nunggu selamanya = bengong total (raw sunyi, DTR & power-cycle tak mempan).
  // 1200ms WAJIB < WDT: kalau timeout lebih panjang dari watchdog,
  // WDT reset MCU di tengah transfer I2C → slave (OLED/RTC) tetap menahan
  // SDA LOW → boot berikutnya nyangkut lagi = loop reset. Wire harus pulih
  // dan melepas bus DULU, baru WDT jadi lapis terakhir.
  Wire.setWireTimeout(1200, true);
  hasRTC = rtcProbe();
  u8g2.begin();
  showSplash();
  delay(1800);
  showLines();
  // Lapis terakhir: hang apa pun >8s (I2C/OLED/parse) = MCU reset sendiri,
  // UNO balik ke splash lalu terima push relay lagi. Tanpa ini bengong abadi
  // sampai tombol fisik dicabut. 8s (bukan 2s) supaya satu transfer I2C
  // nyangkut sesaat tidak langsung me-reset UNO; Wire timeout 1,2s di
  // atas tetap memulihkan bus jauh sebelum WDT menyentuh.
  wdt_enable(WDTO_8S);
}

void loop() {
  wdt_reset(); // makan watchdog tiap iterasi; hang di bawah = reset 8s
  if (clockRestoreAt && (long)(millis() - clockRestoreAt) >= 0) { clockRestoreAt = 0; if(!clockAlwaysMode) showLines(); }
  if(clockAlwaysMode){
    uint32_t ep = nowEpoch();
    if(ep){
      uint32_t minute = ep / 60UL;
      if(minute != lastMinute){ lastMinute = minute; showClockFromEpoch(ep); }
    }
  }
  if (Serial.available()) {
    String s = Serial.readStringUntil('\n');
    s.trim();
    if (s.length() == 0) return;
    // Parser ganti ArduinoJson (lihat jsonmini.h). Buffer char, bukan String:
    // tiap String menambah heap, dan RAM UNO cuma 2 KB.
    const char *js = s.c_str();
    char cmd[14];
    if (!jmStr(js, "\"cmd\"", cmd, sizeof(cmd))) return;
    if (strcmp(cmd, "oled") == 0) {
      if(clockAlwaysMode) return;
      char got[4][JM_STRMAX];
      uint8_t n = jmStrArray(js, "\"lines\"", got, 4);
      if (n) { for (uint8_t i = 0; i < n; i++) lines[i] = got[i]; showLines(); }
    } else if (strcmp(cmd, "clock") == 0) {
      char t[8];
      if (!jmStr(js, "\"text\"", t, sizeof(t))) strcpy(t, "88:88");
      int dur = (int)jmInt(js, "\"dur\"", 10); if (dur <= 0) dur = 10; if (dur > 90) dur = 90;
      uint32_t e = (uint32_t)jmInt(js, "\"epoch\"", 0); if (e > 1700000000UL) syncTime(e);
      showClock(t);
      clockRestoreAt = millis() + (unsigned long)dur * 1000UL;
    } else if (strcmp(cmd, "clockAlways") == 0) {
      int on = (int)jmInt(js, "\"on\"", 0);
      uint32_t e = (uint32_t)jmInt(js, "\"epoch\"", 0);
      if (e > 1700000000UL) syncTime(e);
      clockAlwaysMode = on;
      if (on) {
        lastMinute = 0xFFFFFFFF;
        uint32_t ep = nowEpoch();
        if (ep) showClockFromEpoch(ep);
        else { char t[8]; if (!jmStr(js, "\"text\"", t, sizeof(t))) strcpy(t, "00:00"); showClock(t); }
        clockRestoreAt = 0;
      } else showLines();
    } else if (strcmp(cmd, "sync") == 0) {
      uint32_t e = (uint32_t)jmInt(js, "\"epoch\"", 0);
      if (e > 1700000000UL) syncTime(e);
      if (clockAlwaysMode) { uint32_t ep = nowEpoch(); if (ep) { lastMinute = ep/60UL; showClockFromEpoch(ep); } }
    } else if (strcmp(cmd, "relay") == 0) {
      char id[8];
      // id wajib: tanpa id kita tidak tahu relay mana, jadi jangan ack.
      if (!jmStr(js, "\"id\"", id, sizeof(id))) return;
      int on = (int)jmInt(js, "\"on\"", 0);
      if (strcmp(id, "lamp") == 0){ lampOn = on; digitalWrite(7, on ? LOW : HIGH); digitalWrite(13, on ? HIGH : LOW); }
      if (strcmp(id, "fan") == 0){ fanOn = on; digitalWrite(8, on ? LOW : HIGH); }
      persistRelay(); // simpan ke EEPROM biar reset tidak mematikan beban
      // ack: bukti relay fisik sudah digerakkan (STB tunggu ini, tanpa ack = gagal)
      Serial.print(F("{\"ack\":\"")); Serial.print(id); Serial.print(F("\",\"on\":")); Serial.print(on); Serial.println(F("}"));
    } else if (strcmp(cmd, "ping") == 0) {
      // Heartbeat: STB kirim tiap 5 dtk. Balasan pong membuktikan loop UNO masih
      // hidup — STB memakainya untuk mendeteksi UNO yang reset diam-diam (fd
      // serial masih valid, jadi tanpa ping relay tak pernah di-push ulang).
      Serial.print(F("{\"ack\":\"pong\",\"on\":1,\"lamp\":"));
      Serial.print(lampOn ? 1 : 0);
      Serial.print(F(",\"fan\":"));
      Serial.print(fanOn ? 1 : 0);
      Serial.println(F("}"));
    } else if (strcmp(cmd, "reset") == 0) {
      // ponytail: jump ke 0 = soft reset (tak sebersih DTR/power-cycle); cukup untuk hang loop, DTR fallback di STB.
      asm volatile ("jmp 0");
    }
  }
}
