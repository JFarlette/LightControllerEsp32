#include <Arduino.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <Wire.h>

#include <algorithm>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <vector>

namespace {

constexpr uint8_t RELAY_PIN = 13;
constexpr uint8_t LED_PIN = 2;
constexpr uint8_t RTC_ADDRESS = 0x68;
constexpr uint8_t SDA_PIN = 21;
constexpr uint8_t SCL_PIN = 22;
constexpr char DEFAULT_AP_SSID[] = "LightController";
constexpr char DEFAULT_AP_PASSWORD[] = "LightController123";
constexpr size_t MAX_SCHEDULES = 20;

enum class Mode : uint8_t { Automatic, Manual };
enum class LightState : uint8_t { Off, On };
enum class EventKind : uint8_t { Clock, Sunrise, Sunset };

struct EventTime {
  EventKind kind = EventKind::Clock;
  uint16_t minutes = 0;
  int32_t offsetMinutes = 0;
};

struct SchedulePrototype {
  EventTime on;
  EventTime off;
};

struct SolarAnchor {
  uint8_t month;
  uint8_t day;
  uint16_t sunrise;
  uint16_t sunset;
};

struct DateTime {
  int year;
  int month;
  int day;
  int hour;
  int minute;
  int second;
};

struct Span {
  int64_t start;
  int64_t end;
  EventTime startSource;
};

Preferences preferences;
WebServer server(80);
Mode currentMode = Mode::Automatic;
LightState currentState = LightState::Off;
SolarAnchor longestDay = {6, 21, 306, 1281};
SolarAnchor shortestDay = {12, 21, 544, 1035};
std::vector<SchedulePrototype> schedules;
String apSsid = DEFAULT_AP_SSID;
String apPassword = DEFAULT_AP_PASSWORD;
bool rtcAvailable = false;
DateTime currentDateTime = {};
uint32_t lastRtcCheck = 0;
uint32_t lastScheduleCheck = 0;
String pageError;

String htmlEscape(const String &value) {
  String escaped;
  escaped.reserve(value.length());
  for (size_t i = 0; i < value.length(); ++i) {
    switch (value[i]) {
      case '&': escaped += F("&amp;"); break;
      case '<': escaped += F("&lt;"); break;
      case '>': escaped += F("&gt;"); break;
      case '"': escaped += F("&quot;"); break;
      case '\'': escaped += F("&#39;"); break;
      default: escaped += value[i]; break;
    }
  }
  return escaped;
}

bool isLeapYear(int year) {
  return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
}

int daysInMonth(int year, int month) {
  static const uint8_t lengths[] = {31, 28, 31, 30, 31, 30,
                                    31, 31, 30, 31, 30, 31};
  if (month < 1 || month > 12) return 0;
  if (month == 2 && isLeapYear(year)) return 29;
  return lengths[month - 1];
}

int64_t daysFromCivil(int year, unsigned month, unsigned day) {
  year -= month <= 2;
  const int era = (year >= 0 ? year : year - 399) / 400;
  const unsigned yearOfEra = static_cast<unsigned>(year - era * 400);
  const unsigned dayOfYear =
      (153 * (month + (month > 2 ? static_cast<unsigned>(-3) : 9)) + 2) /
          5 +
      day - 1;
  const unsigned dayOfEra =
      yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;
  return static_cast<int64_t>(era) * 146097 +
         static_cast<int64_t>(dayOfEra) - 719468;
}

void civilFromDays(int64_t serial, int &year, int &month, int &day) {
  serial += 719468;
  const int64_t era = (serial >= 0 ? serial : serial - 146096) / 146097;
  const unsigned dayOfEra = static_cast<unsigned>(serial - era * 146097);
  const unsigned yearOfEra =
      (dayOfEra - dayOfEra / 1460 + dayOfEra / 36524 -
       dayOfEra / 146096) /
      365;
  year = static_cast<int>(yearOfEra) + static_cast<int>(era) * 400;
  const unsigned dayOfYear =
      dayOfEra - (365 * yearOfEra + yearOfEra / 4 - yearOfEra / 100);
  const unsigned monthPrime = (5 * dayOfYear + 2) / 153;
  day = static_cast<int>(dayOfYear - (153 * monthPrime + 2) / 5 + 1);
  month = static_cast<int>(monthPrime) + (monthPrime < 10 ? 3 : -9);
  year += month <= 2;
}

int64_t dateSerial(const DateTime &date) {
  return daysFromCivil(date.year, static_cast<unsigned>(date.month),
                       static_cast<unsigned>(date.day));
}

uint8_t toBcd(uint8_t value) {
  return static_cast<uint8_t>(((value / 10) << 4) | (value % 10));
}

int fromBcd(uint8_t value) {
  return ((value >> 4) * 10) + (value & 0x0F);
}

bool validBcd(uint8_t value) {
  return (value & 0x0F) <= 9 && ((value >> 4) & 0x0F) <= 9;
}

bool rtcRead(DateTime &date) {
  Wire.beginTransmission(RTC_ADDRESS);
  Wire.write(0x00);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom(RTC_ADDRESS, 7) != 7)
    return false;

  uint8_t registers[7];
  for (uint8_t &reg : registers) reg = static_cast<uint8_t>(Wire.read());

  Wire.beginTransmission(RTC_ADDRESS);
  Wire.write(0x0F);
  if (Wire.endTransmission(false) != 0 || Wire.requestFrom(RTC_ADDRESS, 1) != 1)
    return false;
  const uint8_t status = static_cast<uint8_t>(Wire.read());
  if ((status & 0x80) != 0) return false;
  if (!validBcd(registers[0] & 0x7F) || !validBcd(registers[1] & 0x7F) ||
      !validBcd(registers[2] & ((registers[2] & 0x40) ? 0x1F : 0x3F)) ||
      !validBcd(registers[4] & 0x3F) ||
      !validBcd(registers[5] & 0x1F) || !validBcd(registers[6])) {
    return false;
  }

  date.second = fromBcd(registers[0] & 0x7F);
  date.minute = fromBcd(registers[1] & 0x7F);
  if ((registers[2] & 0x40) != 0) {
    int hour = fromBcd(registers[2] & 0x1F);
    if (hour < 1 || hour > 12) return false;
    date.hour = (hour % 12) + ((registers[2] & 0x20) ? 12 : 0);
  } else {
    date.hour = fromBcd(registers[2] & 0x3F);
  }
  date.day = fromBcd(registers[4] & 0x3F);
  date.month = fromBcd(registers[5] & 0x1F);
  date.year = 2000 + fromBcd(registers[6]);

  return date.year >= 2020 && date.year <= 2099 && date.month >= 1 &&
         date.month <= 12 && date.day >= 1 &&
         date.day <= daysInMonth(date.year, date.month) && date.hour >= 0 &&
         date.hour <= 23 && date.minute >= 0 && date.minute <= 59 &&
         date.second >= 0 && date.second <= 59;
}

bool rtcWrite(const DateTime &date) {
  if (date.year < 2000 || date.year > 2099 || date.month < 1 ||
      date.month > 12 || date.day < 1 ||
      date.day > daysInMonth(date.year, date.month) || date.hour < 0 ||
      date.hour > 23 || date.minute < 0 || date.minute > 59 ||
      date.second < 0 || date.second > 59) {
    return false;
  }

  Wire.beginTransmission(RTC_ADDRESS);
  Wire.write(0x00);
  Wire.write(toBcd(static_cast<uint8_t>(date.second)));
  Wire.write(toBcd(static_cast<uint8_t>(date.minute)));
  Wire.write(toBcd(static_cast<uint8_t>(date.hour)));
  Wire.write(toBcd(1));
  Wire.write(toBcd(static_cast<uint8_t>(date.day)));
  Wire.write(toBcd(static_cast<uint8_t>(date.month)));
  Wire.write(toBcd(static_cast<uint8_t>(date.year - 2000)));
  if (Wire.endTransmission() != 0) return false;

  Wire.beginTransmission(RTC_ADDRESS);
  Wire.write(0x0F);
  Wire.write(0x00);
  return Wire.endTransmission() == 0;
}

String trimLower(String value) {
  value.trim();
  value.toLowerCase();
  return value;
}

bool parseTime(const String &input, EventTime &result) {
  String value = trimLower(input);
  value.replace(" ", "");
  const bool isSunrise = value.startsWith("sunrise");
  const bool isSunset = value.startsWith("sunset");
  if (isSunrise || isSunset) {
    const String name = isSunrise ? "sunrise" : "sunset";
    const String offsetText = value.substring(name.length());
    long offset = 0;
    if (offsetText.length()) {
      if ((offsetText[0] != '+' && offsetText[0] != '-') ||
          offsetText.length() == 1) {
        return false;
      }
      for (size_t i = 1; i < offsetText.length(); ++i)
        if (!isDigit(offsetText[i])) return false;
      errno = 0;
      char *end = nullptr;
      offset = strtol(offsetText.c_str(), &end, 10);
      if (errno == ERANGE || end == offsetText.c_str() || *end != '\0' ||
          offset < INT32_MIN || offset > INT32_MAX) {
        return false;
      }
    }
    result.kind = isSunrise ? EventKind::Sunrise : EventKind::Sunset;
    result.minutes = 0;
    result.offsetMinutes = static_cast<int32_t>(offset);
    return true;
  }

  bool hasMeridiem = false;
  bool isPm = false;
  if (value.endsWith("am") || value.endsWith("pm")) {
    hasMeridiem = true;
    isPm = value.endsWith("pm");
    value.remove(value.length() - 2);
  } else if (value.endsWith("a") || value.endsWith("p")) {
    hasMeridiem = true;
    isPm = value.endsWith("p");
    value.remove(value.length() - 1);
  }

  const int colon = value.indexOf(':');
  if (colon < 1 || colon == static_cast<int>(value.length()) - 1 ||
      value.indexOf(':', colon + 1) != -1) {
    return false;
  }
  const String hourText = value.substring(0, colon);
  const String minuteText = value.substring(colon + 1);
  for (size_t i = 0; i < hourText.length(); ++i)
    if (!isDigit(hourText[i])) return false;
  for (size_t i = 0; i < minuteText.length(); ++i)
    if (!isDigit(minuteText[i])) return false;

  int hour = hourText.toInt();
  const int minute = minuteText.toInt();
  if (minute < 0 || minute > 59) return false;
  if (hasMeridiem) {
    if (hour < 1 || hour > 12) return false;
    hour = (hour % 12) + (isPm ? 12 : 0);
  } else if (hour < 0 || hour > 23) {
    return false;
  }
  result.kind = EventKind::Clock;
  result.minutes = static_cast<uint16_t>(hour * 60 + minute);
  result.offsetMinutes = 0;
  return true;
}

String formatTime(uint16_t minutes) {
  const int hour24 = minutes / 60;
  const int hour12 = hour24 % 12 == 0 ? 12 : hour24 % 12;
  char text[16];
  snprintf(text, sizeof(text), "%d:%02u %s", hour12, minutes % 60,
           hour24 < 12 ? "am" : "pm");
  return String(text);
}

String eventText(const EventTime &event, uint16_t resolvedMinutes) {
  String text = formatTime(resolvedMinutes);
  if (event.kind != EventKind::Clock) {
    text += event.kind == EventKind::Sunrise ? F(" (sunrise")
                                             : F(" (sunset");
    if (event.offsetMinutes > 0) text += '+';
    if (event.offsetMinutes != 0) {
      text += String(event.offsetMinutes);
      text += F(" min");
    }
    text += ')';
  }
  return text;
}

String eventValue(const EventTime &event) {
  if (event.kind != EventKind::Clock) {
    String value = event.kind == EventKind::Sunrise ? F("Sunrise") : F("Sunset");
    if (event.offsetMinutes > 0) value += '+';
    if (event.offsetMinutes != 0) value += String(event.offsetMinutes);
    return value;
  }
  return formatTime(event.minutes);
}

int dayOfYear(int month, int day) {
  static const uint16_t starts[] = {0, 31, 59, 90, 120, 151,
                                    181, 212, 243, 273, 304, 334};
  if (month < 1 || month > 12) return 1;
  return starts[month - 1] + day;
}

uint16_t resolveSolar(uint8_t month, uint8_t day, bool sunrise) {
  const int longest = dayOfYear(longestDay.month, longestDay.day);
  const int shortest = dayOfYear(shortestDay.month, shortestDay.day);
  const int today = dayOfYear(month, day);
  const int distanceToToday = (today - longest + 365) % 365;
  const int distanceToShortest = (shortest - longest + 365) % 365;
  const int distanceOtherWay = 365 - distanceToShortest;
  const double angle =
      distanceToToday <= distanceToShortest
          ? PI * distanceToToday / max(1, distanceToShortest)
          : PI + PI * (distanceToToday - distanceToShortest) /
                     max(1, distanceOtherWay);

  const double longestValue = sunrise ? longestDay.sunrise : longestDay.sunset;
  const double shortestValue = sunrise ? shortestDay.sunrise : shortestDay.sunset;
  const double mean = (longestValue + shortestValue) / 2.0;
  const double amplitude = (shortestValue - longestValue) / 2.0;
  const double value = mean - amplitude * cos(angle);
  return static_cast<uint16_t>(constrain(static_cast<int>(lround(value)), 0, 1439));
}

int64_t resolveEvent(const EventTime &event, uint8_t month, uint8_t day) {
  if (event.kind == EventKind::Sunrise)
    return static_cast<int64_t>(resolveSolar(month, day, true)) +
           event.offsetMinutes;
  if (event.kind == EventKind::Sunset)
    return static_cast<int64_t>(resolveSolar(month, day, false)) +
           event.offsetMinutes;
  return event.minutes;
}

uint16_t minuteOfDay(int64_t minutes) {
  minutes %= 1440;
  if (minutes < 0) minutes += 1440;
  return static_cast<uint16_t>(minutes);
}

std::vector<Span> spansForDays(int64_t firstDay, int64_t lastDay) {
  std::vector<Span> spans;
  for (int64_t day = firstDay; day <= lastDay; ++day) {
    int year;
    int month;
    int date;
    civilFromDays(day, year, month, date);
    for (const SchedulePrototype &prototype : schedules) {
      const int64_t on = resolveEvent(prototype.on, month, date);
      const int64_t off = resolveEvent(prototype.off, month, date);
      int64_t start = day * 1440 + on;
      int64_t end = day * 1440 + off;
      if (off < on) {
        if (prototype.off.kind == EventKind::Sunrise &&
            on < static_cast<int64_t>(resolveSolar(month, date, false))) {
          continue;
        }
        end += 1440;
      }
      if (end > start) spans.push_back({start, end, prototype.on});
    }
  }

  std::sort(spans.begin(), spans.end(),
            [](const Span &left, const Span &right) {
              return left.start < right.start ||
                     (left.start == right.start && left.end < right.end);
            });
  std::vector<Span> merged;
  for (const Span &span : spans) {
    if (merged.empty() || span.start > merged.back().end) {
      merged.push_back(span);
    } else if (span.end > merged.back().end) {
      merged.back().end = span.end;
    }
  }
  return merged;
}

void applyState(LightState state) {
  const bool changed = currentState != state;
  currentState = state;
  const uint8_t level = state == LightState::On ? HIGH : LOW;
  digitalWrite(RELAY_PIN, level);
  digitalWrite(LED_PIN, level);
  if (changed) preferences.putUChar("state", static_cast<uint8_t>(state));
}

void updateSchedule() {
  if (!rtcAvailable || currentMode != Mode::Automatic) return;
  const int64_t now = dateSerial(currentDateTime) * 1440 +
                      currentDateTime.hour * 60 + currentDateTime.minute;
  const int64_t today = dateSerial(currentDateTime);
  const std::vector<Span> spans = spansForDays(today - 1, today + 2);
  bool shouldBeOn = false;
  for (const Span &span : spans) {
    if (now >= span.start && now < span.end) {
      shouldBeOn = true;
      break;
    }
  }
  applyState(shouldBeOn ? LightState::On : LightState::Off);
}

String modeName() {
  return currentMode == Mode::Automatic ? F("Automatic") : F("Manual");
}

String stateName() {
  return currentState == LightState::On ? F("On") : F("Off");
}

String dateTimeText(const DateTime &date) {
  const int hour12 = date.hour % 12 == 0 ? 12 : date.hour % 12;
  char text[40];
  snprintf(text, sizeof(text), "%04d / %02d / %02d - %d:%02d %s", date.year,
           date.month, date.day, hour12, date.minute,
           date.hour < 12 ? "am" : "pm");
  return String(text);
}

String nextEventText() {
  if (!rtcAvailable || schedules.empty()) return F("No upcoming events");
  const int64_t now = dateSerial(currentDateTime) * 1440 +
                      currentDateTime.hour * 60 + currentDateTime.minute;
  const std::vector<Span> spans =
      spansForDays(dateSerial(currentDateTime) - 1,
                   dateSerial(currentDateTime) + 2);
  for (const Span &span : spans) {
    if (span.start > now)
      return String(F("Lights: On at ")) +
             eventText(span.startSource, minuteOfDay(span.start));
    if (span.end > now && span.start <= now)
      return String(F("Lights: Off at ")) +
             formatTime(minuteOfDay(span.end));
  }
  return F("No upcoming events");
}

String basePage(const String &title, const String &body,
                bool autoRefresh = false) {
  String page = F("<!doctype html><html><head><meta charset='utf-8'>"
                  "<meta name='viewport' content='width=device-width,initial-scale=1'>");
  if (autoRefresh) page += F("<meta http-equiv='refresh' content='20'>");
  page += F("<title>Light Controller - ");
  page += title;
  page += F("</title><style>"
            "body{font-family:Arial,sans-serif;max-width:760px;margin:2rem auto;"
            "padding:0 1rem;color:#17202a}h1{margin-bottom:1.2rem}"
            "button,.button{font-size:1rem;padding:.65rem 1rem;margin:.35rem;"
            "background:#1769aa;color:white;border:0;border-radius:4px;"
            "text-decoration:none;cursor:pointer}input,select{font-size:1rem;"
            "padding:.45rem;max-width:100%}table{border-collapse:collapse;width:100%;"
            "margin:1rem 0}th,td{border:1px solid #bbb;padding:.5rem;text-align:left}"
            ".error{color:#a00;font-weight:bold}.status{font-size:1.15rem;"
            "line-height:1.8}.main-nav a{display:block;box-sizing:border-box;"
            "width:100%;margin:.5rem 0;text-align:center}"
            ".config-actions button,.schedule-actions button{display:block;width:100%;"
            "box-sizing:border-box;margin:.5rem 0}"
            ".manual-actions button,.manual-actions a{display:block;width:100%;"
            "box-sizing:border-box;margin:.5rem 0;text-align:center}"
            ".numeric-field{width:4rem;box-sizing:border-box}"
            ".year-field{width:5.2rem}.time{width:7rem;box-sizing:border-box}"
            ".small{padding:.35rem .65rem}"
            "</style></head><body><h1>");
  page += title;
  page += F("</h1>");
  if (pageError.length()) {
    page += F("<p class='error'>");
    page += htmlEscape(pageError);
    page += F("</p>");
  }
  page += body;
  page += F("</body></html>");
  return page;
}

void sendPage(const String &title, const String &body,
              bool autoRefresh = false, int status = 200) {
  server.send(status, "text/html; charset=utf-8",
              basePage(title, body, autoRefresh));
}

String mainPageBody() {
  String body = F("<div class='status'>");
  if (rtcAvailable) {
    body += htmlEscape(dateTimeText(currentDateTime));
  } else {
    body += F("<span class='error'>RTC Error</span>");
  }
  body += F("<br>Mode: ");
  body += modeName();
  body += F("<br>Lights: ");
  body += stateName();
  if (currentMode == Mode::Automatic) {
    body += F("<br>");
    body += htmlEscape(nextEventText());
  }
  body += F("</div><div class='main-nav'><a class='button' href='/manual'>Manual</a>"
            "<a class='button' href='/automatic'>Automatic</a>"
            "<a class='button' href='/config'>Configuration</a></div>");
  return body;
}

void handleMain() {
  pageError = "";
  sendPage(F("Main"), mainPageBody(), true);
}

void handleManual() {
  pageError = "";
  String body = F("<p class='status'>Lights: ");
  body += stateName();
  body += F("</p><div class='manual-actions'><form method='post' "
            "action='/toggle'><button type='submit'>");
  body += currentState == LightState::On ? F("Off") : F("On");
  body += F("</button></form><a class='button' href='/'>Back</a></div>");
  sendPage(F("Manual"), body);
}

void handleToggle() {
  currentMode = Mode::Manual;
  preferences.putUChar("mode", static_cast<uint8_t>(currentMode));
  applyState(currentState == LightState::On ? LightState::Off : LightState::On);
  server.sendHeader("Location", "/manual");
  server.send(303);
}

String automaticPageBody() {
  String body = F("<h2>Daily Light Schedule</h2>"
                  "<form method='post' action='/schedule' id='scheduleForm'>"
                  "<table><thead><tr><th><button class='small' type='button' "
                  "onclick='addSchedule()'>+</button></th><th>State</th>"
                  "<th>Time (12/24-hour or Sunrise/Sunset +/- minutes)</th></tr>"
                  "</thead>"
                  "<tbody id='scheduleRows'>");
  for (size_t i = 0; i < schedules.size(); ++i) {
    body += F("<tr class='schedule-start'><td rowspan='2'><button "
              "class='small' type='button' onclick='removeSchedule(this)'>-"
              "</button></td><td>On</td><td><input class='time' name='on");
    body += String(i);
    body += F("' value='");
    body += htmlEscape(eventValue(schedules[i].on));
    body += F("' required></td></tr><tr class='schedule-end'><td>Off</td><td>"
              "<input class='time' name='off");
    body += String(i);
    body += F("' value='");
    body += htmlEscape(eventValue(schedules[i].off));
    body += F("' required></td></tr>");
  }
  body += F("</tbody></table><input type='hidden' id='count' name='count' "
            "value='");
  body += String(schedules.size());
  body += F("'><div class='schedule-actions'><button type='submit'>Start Schedule"
            "</button><button type='button' onclick='goBack()'>Back</button></div>"
            "</form>"
            "<script>"
            "let dirty=false;document.getElementById('scheduleForm').addEventListener"
            "('input',()=>dirty=true);"
            "function renumber(){let rows=document.querySelectorAll('#scheduleRows "
            "tr.schedule-start');rows.forEach((r,i)=>{r.nextElementSibling.query"
            "Selector('input').name='off'+i;r.querySelector('input').name='on'+i});"
            "document.getElementById('count').value=rows.length;}"
            "function addSchedule(){let b=document.getElementById('scheduleRows');"
            "let i=b.querySelectorAll('tr.schedule-start').length;"
            "b.insertAdjacentHTML('beforeend',`<tr class=\"schedule-start\"><td "
            "rowspan=\"2\"><button class=\"small\" type=\"button\" "
            "onclick=\"removeSchedule(this)\">-</button></td><td>On</td><td>"
            "<input class=\"time\" name=\"on${i}\" value=\"12:00am\" required>"
            "</td></tr><tr class=\"schedule-end\"><td>Off</td><td><input "
            "class=\"time\" name=\"off${i}\" value=\"12:00am\" required></td>"
            "</tr>`);dirty=true;renumber();}"
            "function removeSchedule(btn){let r=btn.closest('tr');r.nextElement"
            "Sibling.remove();r.remove();dirty=true;renumber();}"
            "function goBack(){if(!dirty||confirm('Discard schedule changes?'))"
            "location.href='/';}"
            "document.getElementById('scheduleForm').addEventListener('submit',e=>"
            "{let ok=true;document.querySelectorAll('.time').forEach(x=>{let v="
            "x.value.trim();let valid=/^(sunrise|sunset)([+-]\\d+)?$/i.test(v)||"
            "/^(\\d{1,2}):(\\d{2})\\s*(am|pm|a|p)?$/i.test(v);"
            "x.style.borderColor=valid?'':'red';if(!valid)ok=false});"
            "if(!ok){e.preventDefault();alert('Correct the highlighted times.')}});"
            "</script>");
  return body;
}

void handleAutomatic() {
  pageError = "";
  sendPage(F("Automatic"), automaticPageBody());
}

void handleSaveSchedule() {
  const int count = server.arg("count").toInt();
  if (count < 0 || count > static_cast<int>(MAX_SCHEDULES)) {
    pageError = F("The schedule must contain between 0 and 20 periods.");
    sendPage(F("Automatic"), automaticPageBody(), false, 400);
    pageError = "";
    return;
  }
  std::vector<SchedulePrototype> proposed;
  for (int i = 0; i < count; ++i) {
    EventTime on;
    EventTime off;
    if (!parseTime(server.arg("on" + String(i)), on) ||
        !parseTime(server.arg("off" + String(i)), off)) {
      pageError =
          F("Invalid time. Use a clock time, Sunrise, or Sunset with an optional "
            "whole-minute offset.");
      sendPage(F("Automatic"), automaticPageBody(), false, 400);
      pageError = "";
      return;
    }
    proposed.push_back({on, off});
  }

  schedules = proposed;
  String stored;
  for (size_t i = 0; i < schedules.size(); ++i) {
    if (i) stored += ';';
    stored += eventValue(schedules[i].on);
    stored += '|';
    stored += eventValue(schedules[i].off);
  }
  preferences.putString("schedule", stored);
  currentMode = Mode::Automatic;
  preferences.putUChar("mode", static_cast<uint8_t>(currentMode));
  updateSchedule();
  server.sendHeader("Location", "/");
  server.send(303);
}

String configPageBody() {
  const int hour12 = currentDateTime.hour % 12 == 0 ? 12 : currentDateTime.hour % 12;
  String body = F("<form method='post' action='/config' id='configForm'>"
                  "<h2>Current Date &amp; Time</h2><p>Year: <input class='numeric-field "
                  "year-field' type='number' "
                  "name='year' min='2000' max='2099' required value='");
  body += String(currentDateTime.year);
  body += F("'> Month: <input class='numeric-field' type='number' name='month' "
            "min='1' max='12' "
            "required value='");
  body += String(currentDateTime.month);
  body += F("'> Day: <input class='numeric-field' type='number' name='day' "
            "min='1' max='31' "
            "required value='");
  body += String(currentDateTime.day);
  body += F("'></p><p>Time: <input class='numeric-field' type='number' "
            "name='hour' min='1' max='12' "
            "required value='");
  body += String(hour12);
  body += F("'> : <input class='numeric-field' type='number' name='minute' "
            "min='0' max='59' "
            "required value='");
  body += String(currentDateTime.minute);
  body += F("'> <select name='ampm'><option");
  if (currentDateTime.hour < 12) body += F(" selected");
  body += F(">am</option><option");
  if (currentDateTime.hour >= 12) body += F(" selected");
  body += F(">pm</option></select></p>");

  const SolarAnchor anchors[] = {longestDay, shortestDay};
  const char *titles[] = {"Longest Day", "Shortest Day"};
  const char *prefixes[] = {"long", "short"};
  for (size_t i = 0; i < 2; ++i) {
    body += F("<h2>");
    body += titles[i];
    body += F("</h2><p>Month: <input class='numeric-field' type='number' "
              "min='1' max='12' "
              "required name='");
    body += prefixes[i];
    body += F("Month' value='");
    body += String(anchors[i].month);
    body += F("'> Day: <input class='numeric-field' type='number' min='1' "
              "max='31' required name='");
    body += prefixes[i];
    body += F("Day' value='");
    body += String(anchors[i].day);
    body += F("'></p><p>Sunrise: <input class='time' required name='");
    body += prefixes[i];
    body += F("Rise' value='");
    body += formatTime(anchors[i].sunrise);
    body += F("'> Sunset: <input class='time' required name='");
    body += prefixes[i];
    body += F("Set' value='");
    body += formatTime(anchors[i].sunset);
    body += F("'></p>");
  }
  body += F("<div class='config-actions'><button type='submit'>Set</button>"
            "<button type='button' onclick='goBack()'>Back</button></div></form>"
            "<script>let dirty=false;document.getElementById('configForm')"
            ".addEventListener('input',()=>dirty=true);"
            "function goBack(){if(!dirty||confirm('Discard configuration changes?'))"
            "location.href='/';}</script>");
  return body;
}

bool readIntArg(const char *name, int minValue, int maxValue, int &value) {
  if (!server.hasArg(name) || server.arg(name).length() == 0) return false;
  for (size_t i = 0; i < server.arg(name).length(); ++i)
    if (!isDigit(server.arg(name)[i])) return false;
  value = server.arg(name).toInt();
  return value >= minValue && value <= maxValue;
}

bool readAnchor(const char *prefix, SolarAnchor &anchor) {
  int month;
  int day;
  EventTime sunrise;
  EventTime sunset;
  if (!readIntArg((String(prefix) + "Month").c_str(), 1, 12, month) ||
      !readIntArg((String(prefix) + "Day").c_str(), 1, 31, day) ||
      !parseTime(server.arg(String(prefix) + "Rise"), sunrise) ||
      !parseTime(server.arg(String(prefix) + "Set"), sunset) ||
      sunrise.kind != EventKind::Clock || sunset.kind != EventKind::Clock ||
      day > daysInMonth(2001, month)) {
    return false;
  }
  anchor = {static_cast<uint8_t>(month), static_cast<uint8_t>(day),
            sunrise.minutes, sunset.minutes};
  return true;
}

void saveAnchor(const char *prefix, const SolarAnchor &anchor) {
  preferences.putUChar((String(prefix) + "m").c_str(), anchor.month);
  preferences.putUChar((String(prefix) + "d").c_str(), anchor.day);
  preferences.putUShort((String(prefix) + "r").c_str(), anchor.sunrise);
  preferences.putUShort((String(prefix) + "s").c_str(), anchor.sunset);
}

void handleConfig() {
  pageError = "";
  if (rtcAvailable) {
    sendPage(F("Configuration"), configPageBody());
    return;
  }
  currentDateTime = {2026, 1, 1, 0, 0, 0};
  sendPage(F("Configuration"), configPageBody());
}

void handleSaveConfig() {
  int year;
  int month;
  int day;
  int hour;
  int minute;
  SolarAnchor newLongest;
  SolarAnchor newShortest;
  const bool valid = readIntArg("year", 2020, 2099, year) &&
                     readIntArg("month", 1, 12, month) &&
                     readIntArg("day", 1, 31, day) &&
                     readIntArg("hour", 1, 12, hour) &&
                     readIntArg("minute", 0, 59, minute) &&
                     day <= daysInMonth(year, month) &&
                     (server.arg("ampm") == "am" || server.arg("ampm") == "pm") &&
                     readAnchor("long", newLongest) &&
                     readAnchor("short", newShortest);
  if (!valid) {
    pageError = F("Invalid date, time, or solar anchor values. No changes were saved.");
    sendPage(F("Configuration"), configPageBody(), false, 400);
    pageError = "";
    return;
  }
  hour = (hour % 12) + (server.arg("ampm") == "pm" ? 12 : 0);
  DateTime newDateTime = {year, month, day, hour, minute, 0};
  if (!rtcWrite(newDateTime)) {
    pageError = F("Could not write the RTC. Check the DS3231 connection.");
    sendPage(F("Configuration"), configPageBody(), false, 503);
    pageError = "";
    return;
  }
  longestDay = newLongest;
  shortestDay = newShortest;
  saveAnchor("long", longestDay);
  saveAnchor("short", shortestDay);
  currentDateTime = newDateTime;
  rtcAvailable = true;
  updateSchedule();
  server.sendHeader("Location", "/");
  server.send(303);
}

bool validStoredTime(const String &value, EventTime &event) {
  return parseTime(value, event);
}

void loadSettings() {
  preferences.begin("lightctrl", false);
  currentMode = static_cast<Mode>(
      preferences.getUChar("mode", static_cast<uint8_t>(Mode::Automatic)) == 1
          ? Mode::Manual
          : Mode::Automatic);
  currentState = static_cast<LightState>(
      preferences.getUChar("state", static_cast<uint8_t>(LightState::Off)) == 1
          ? LightState::On
          : LightState::Off);

  longestDay.month = preferences.getUChar("longm", longestDay.month);
  longestDay.day = preferences.getUChar("longd", longestDay.day);
  longestDay.sunrise = preferences.getUShort("longr", longestDay.sunrise);
  longestDay.sunset = preferences.getUShort("longs", longestDay.sunset);
  shortestDay.month = preferences.getUChar("shortm", shortestDay.month);
  shortestDay.day = preferences.getUChar("shortd", shortestDay.day);
  shortestDay.sunrise = preferences.getUShort("shortr", shortestDay.sunrise);
  shortestDay.sunset = preferences.getUShort("shorts", shortestDay.sunset);

  apSsid = preferences.getString("ssid", DEFAULT_AP_SSID);
  apPassword = preferences.getString("password", DEFAULT_AP_PASSWORD);
  if (apSsid.length() == 0) apSsid = DEFAULT_AP_SSID;
  if (apPassword.length() < 8) apPassword = DEFAULT_AP_PASSWORD;
  if (!preferences.isKey("ssid")) preferences.putString("ssid", apSsid);
  if (!preferences.isKey("password"))
    preferences.putString("password", apPassword);

  const String encoded = preferences.getString("schedule", "");
  if (encoded.length() == 0 && !preferences.isKey("schedule")) {
    EventTime sunrise{EventKind::Sunrise, 0, 15};
    EventTime sunset{EventKind::Sunset, 0, -15};
    schedules.push_back({EventTime{EventKind::Clock, 330}, sunrise});
    schedules.push_back({sunset, EventTime{EventKind::Clock, 30}});
    String defaults = F("5:30 am|Sunrise+15;Sunset-15|12:30 am");
    preferences.putString("schedule", defaults);
  } else {
    int start = 0;
    while (start < encoded.length() && schedules.size() < MAX_SCHEDULES) {
      const int end = encoded.indexOf(';', start);
      const String item = end < 0 ? encoded.substring(start)
                                  : encoded.substring(start, end);
      const int separator = item.indexOf('|');
      EventTime on;
      EventTime off;
      if (separator > 0 &&
          validStoredTime(item.substring(0, separator), on) &&
          validStoredTime(item.substring(separator + 1), off)) {
        schedules.push_back({on, off});
      }
      if (end < 0) break;
      start = end + 1;
    }
  }
}

void updateRtc() {
  DateTime readDate;
  rtcAvailable = rtcRead(readDate);
  if (rtcAvailable) {
    currentDateTime = readDate;
  } else {
    applyState(LightState::Off);
  }
}

void setupRoutes() {
  server.on("/", HTTP_GET, handleMain);
  server.on("/manual", HTTP_GET, handleManual);
  server.on("/toggle", HTTP_POST, handleToggle);
  server.on("/automatic", HTTP_GET, handleAutomatic);
  server.on("/schedule", HTTP_POST, handleSaveSchedule);
  server.on("/config", HTTP_GET, handleConfig);
  server.on("/config", HTTP_POST, handleSaveConfig);
  server.onNotFound([]() { server.send(404, "text/plain", "Not found"); });
}

}  // namespace

void setup() {
  pinMode(RELAY_PIN, OUTPUT);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(RELAY_PIN, LOW);
  digitalWrite(LED_PIN, LOW);

  loadSettings();
  Wire.begin(SDA_PIN, SCL_PIN);
  updateRtc();
  if (!rtcAvailable) applyState(LightState::Off);
  else if (currentMode == Mode::Automatic) updateSchedule();
  else applyState(currentState);

  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(apSsid.c_str(), apPassword.c_str())) {
    apSsid = DEFAULT_AP_SSID;
    apPassword = DEFAULT_AP_PASSWORD;
    preferences.putString("ssid", apSsid);
    preferences.putString("password", apPassword);
    WiFi.softAP(apSsid.c_str(), apPassword.c_str());
  }

  setupRoutes();
  server.begin();
}

void loop() {
  server.handleClient();
  const uint32_t now = millis();
  if (now - lastRtcCheck >= 1000) {
    lastRtcCheck = now;
    updateRtc();
  }
  if (now - lastScheduleCheck >= 500) {
    lastScheduleCheck = now;
    if (currentMode == Mode::Automatic) {
      if (rtcAvailable) updateSchedule();
      else applyState(LightState::Off);
    }
  }
  delay(2);
}
