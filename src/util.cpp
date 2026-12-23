#include "util.h"
#include <sys/time.h>
#include <esp_system.h>

String uuidV4() {
  uint8_t b[16];
  esp_fill_random(b, sizeof b);
  b[6] = (b[6] & 0x0F) | 0x40;
  b[8] = (b[8] & 0x3F) | 0x80;
  char s[37];
  snprintf(s, sizeof s, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
           b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
  return String(s);
}

bool isUuid(const String& v) {
  if (v.length() != 36) return false;
  for (int i = 0; i < 36; i++) {
    char c = v[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) { if (c != '-') return false; }
    else if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

bool isHex64(const String& v) {
  if (v.length() != 64) return false;
  for (int i = 0; i < 64; i++) if (!isxdigit((unsigned char)v[i])) return false;
  return true;
}

static int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

bool parseInstant(const char* s, int64_t& ms, String* order) {
  if (!s) return false;
  int Y, M, D, h, m, sec, n = 0;
  if (sscanf(s, "%4d-%2d-%2dT%2d:%2d:%2d%n", &Y, &M, &D, &h, &m, &sec, &n) != 6 || n != 19) return false;
  const char* p = s + n;
  char frac[10] = "000000000";
  int digits = 0;
  if (*p == '.') {
    p++;
    while (isdigit((unsigned char)*p)) { if (digits < 9) frac[digits] = *p; digits++; p++; }
    if (digits == 0) return false;
  }
  if (*p != 'Z' || p[1] != '\0') return false;
  static const int dim[] = {31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  if (M < 1 || M > 12 || D < 1 || D > dim[M - 1] || h > 23 || m > 59 || sec > 59) return false;
  if (M == 2 && D == 29 && !((Y % 4 == 0 && Y % 100 != 0) || Y % 400 == 0)) return false;
  int msPart = (frac[0] - '0') * 100 + (frac[1] - '0') * 10 + (frac[2] - '0');
  ms = ((((daysFromCivil(Y, M, D) * 24 + h) * 60 + m) * 60 + sec) * 1000) + msPart;
  if (order) {
    char buf[40];
    snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%sZ", Y, M, D, h, m, sec, frac);
    *order = buf;
  }
  return true;
}

String isoFromMs(int64_t ms) {
  time_t t = (time_t)(ms / 1000);
  struct tm tmv;
  gmtime_r(&t, &tmv);
  char buf[32];
  snprintf(buf, sizeof buf, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", tmv.tm_year + 1900, tmv.tm_mon + 1,
           tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, (int)(ms % 1000));
  return String(buf);
}

int64_t nowMs() {
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

bool timeValid() { return nowMs() > 1700000000000LL; }   // SNTP đã đồng bộ

String hexLower(const uint8_t* data, size_t len) {
  static const char* d = "0123456789abcdef";
  String out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; i++) { out += d[data[i] >> 4]; out += d[data[i] & 15]; }
  return out;
}
