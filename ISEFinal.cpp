// ISEFinal.cpp — ISE Weather Project (logging + data‑processing)
// -----------------------------------------------------------------------------
//   g++ -std=c++17 ISEFinal.cpp -lcpprest -lssl -lcrypto -o weather
// -----------------------------------------------------------------------------

#include <cpprest/http_client.h>
#include <cpprest/json.h>

#include <iostream>
#include <sstream>
#include <string>
#include <iomanip>
#include <ctime>
#include <cmath>

#include <fstream>
#include <chrono>
#include <limits>
#include <locale>
#include <unordered_map>
#include <tuple>
#include <initializer_list>

using namespace web;
using namespace web::http;
using namespace web::http::client;

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                              UTILITIES                                   ║
// ╚══════════════════════════════════════════════════════════════════════════╝
namespace util {

inline std::wstring urlEncodeLocation(const std::wstring& raw)
{
    std::wstring out;  out.reserve(raw.size());
    for (wchar_t c : raw) out += (c == L' ') ? L"%20" : std::wstring(1, c);
    return out;
}

inline std::wstring compass(double deg)
{
    static const std::wstring_view dirs[]
    {
        L"North", L"Northeast", L"East", L"Southeast",
        L"South", L"Southwest", L"West", L"Northwest"};
    int idx = static_cast<int>(std::floor((deg + 22.5) / 45.0)) % 8;
    return std::wstring(dirs[idx]);
}

inline bool parseISODate(const std::wstring& s, std::tm& out)
{
    std::wistringstream ss(s);
    ss >> std::get_time(&out, L"%Y-%m-%d");
    if (ss.fail()) return false;
    out.tm_hour = out.tm_min = out.tm_sec = 0;
    return true;
}

inline time_t toTimeT(const std::tm& tm) { return std::mktime(const_cast<std::tm*>(&tm)); }

inline time_t todayMidnight()
{
    time_t now = time(nullptr); std::tm loc{};
    localtime_s(&loc, &now);
    loc.tm_hour = loc.tm_min = loc.tm_sec = 0;
    return std::mktime(&loc);
}

} // namespace util

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                        CSV  LOGGING  +  ALERTS                           ║
// ╚══════════════════════════════════════════════════════════════════════════╝
namespace log_utils {

// ── FIX 1: add dataDate parameter & change header column name ──────────────
inline void logReading(const std::wstring& dataDate,
                       const std::wstring& sensor,
                       double value,
                       const std::wstring& loc)
{
    std::wofstream file(L"weather_log.csv", std::ios::app);
    if (!file) { std::wcerr << L"[logger] Cannot open weather_log.csv\n"; return; }

    if (file.tellp() == 0)
        file << L"date,sensor,reading,location\n";

    file << dataDate << L',' << sensor << L',' << value << L',' << loc << L'\n';
}

inline void anomalyCheck(const std::wstring& sensor, double v, const std::wstring& loc)
{
    bool alert = false;
    if (sensor == L"Temperature" && (v > 100.0 || v < 20.0)) alert = true;
    if (sensor == L"Humidity"    && (v > 90.0  || v < 10.0)) alert = true;
    if (sensor == L"Pressure"    && (v > 1030.0|| v < 980.0))alert = true;
    if (sensor == L"WindSpeed"   &&  v > 40.0)               alert = true;

    if (alert)
        std::wcerr << L"[ALERT] " << sensor << L" anomaly (" << v << L") at " << loc << L'\n';
}

} // namespace log_utils

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                     DAILY‑STATS  /  DATA‑PROCESSING                      ║
// ╚══════════════════════════════════════════════════════════════════════════╝
namespace stats 
{

struct Rec { double sum = 0; size_t n = 0; };

struct Key 
{
    std::wstring sensor;
    std::wstring loc;
    bool operator==(const Key& o) const noexcept 
    {
        return sensor == o.sensor && loc == o.loc;
    }
};

struct KeyHash 
{
    std::size_t operator()(const Key& k) const noexcept
    {
        return std::hash<std::wstring>()(k.sensor) ^
              (std::hash<std::wstring>()(k.loc) << 1);
    }
};

struct DayStats 
{
    std::unordered_map<Key, Rec, KeyHash> bucket;
};

inline DayStats computeDay(const std::wstring& date)
{
    DayStats ds;
    std::wifstream f(L"weather_log.csv");
    if (!f) { std::wcerr << L"No log found.\n"; return ds; }

    std::wstring line; std::getline(f, line);          // skip header
    while (std::getline(f, line)) {
        std::wistringstream ss(line);
        std::wstring ts, sensor, val, loc;
        std::getline(ss, ts,     L',');
        std::getline(ss, sensor, L',');
        std::getline(ss, val,    L',');
        std::getline(ss, loc);

        if (ts != date) continue;                      // column is now the date
        auto& r = ds.bucket[{sensor, loc}];
        r.sum += std::stod(val);  r.n++;
    }
    return ds;
}

inline void printDayAverages(const DayStats& ds)
{
    if (ds.bucket.empty()) { std::wcout << L"No data for that date.\n"; return; }
    std::wcout << L"Sensor,Location,Average\n";
    for (const auto& [key, rec] : ds.bucket) 
    {
        const auto& [sensor, loc] = key;
        std::wcout << sensor << L',' << loc << L',' << rec.sum / rec.n << L'\n';
    }
}

inline bool avgFor(const DayStats& ds,
                   const std::wstring& sensor, const std::wstring& loc,
                   double& out)
{
    auto it = ds.bucket.find({sensor, loc});
    if (it == ds.bucket.end()) return false;
    out = it->second.sum / it->second.n;
    return true;
}

} // namespace stats

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                          WEATHER  SERVICE                                ║
// ╚══════════════════════════════════════════════════════════════════════════╝
class WeatherService
{
    const std::wstring apiKey_ = L"SVP45VM8YWF84VZJ5XQNAU2KZ";

    static std::wstring advisory(double uv, double t, double wind)
    {
        std::wstring txt;
        if (uv > 6)   txt += L"- UV index high - sunscreen.\n";
        if (t > 90)   txt += L"- Very hot - stay hydrated.\n";
        if (t < 38)   txt += L"- Cold - dress warmly.\n";
        if (wind > 20)txt += L"- Windy - secure objects.\n";
        return txt;
    }
public:
    void request(const std::wstring& location,
                 const std::wstring& date,
                 bool forecast) const;
};

// ── FIX 2: use dataDate + raw location in logging ──────────────────────────
void WeatherService::request(const std::wstring& loc,
                             const std::wstring& date,
                             bool forecast) const
{
    const auto qloc = util::urlEncodeLocation(loc);
    const auto url = L"https://weather.visualcrossing.com/VisualCrossingWebServices"
                     L"/rest/services/timeline/" + qloc + L"/" + date + L"?key=" + apiKey_;

    http_client{ url }.request(methods::GET)
    .then([](http_response r) {
        return r.status_code() == status_codes::OK
               ? r.extract_json()
               : pplx::task_from_result(json::value());
    })
    .then([forecast, loc](json::value j) 
    {               // capture raw loc
        if (j.is_null()) { std::wcerr << L"Failed to retrieve data.\n"; return; }
        const auto& day = j.at(U("days"))[0];

        double temp     = day.at(U("temp")).as_double();
        double humid    = day.at(U("humidity")).as_double();
        double uv       = day.at(U("uvindex")).as_double();
        double windSPD  = day.at(U("windspeed")).as_double();
        double windDIR  = day.at(U("winddir")).as_double();
        double pressure = day.has_field(U("sealevelpressure"))
                          ? day.at(U("sealevelpressure")).as_double()
                          : std::numeric_limits<double>::quiet_NaN();

        auto sunrise = day.at(U("sunrise")).as_string();
        auto sunset  = day.at(U("sunset")).as_string();

        const std::wstring dataDate = day.at(U("datetime")).as_string(); // YYYY‑MM‑DD

        std::wcout << L"Temperature : " << temp << L" °F\n"
                   << L"Humidity    : " << humid << L" %\n"
                   << L"Pressure    : " << pressure << L" hPa\n"
                   << L"UV index    : " << uv << L"\n"
                   << L"Wind speed  : " << windSPD << L" km/h\n"
                   << L"Wind dir    : " << windDIR << L"° (" << util::compass(windDIR) << L")\n"
                   << L"Sunrise     : " << sunrise << L"\n"
                   << L"Sunset      : " << sunset << L"\n";

        if (forecast) 
        {
            auto note = advisory(uv, temp, windSPD);
            if (!note.empty()) std::wcout << L"\nAdvisories:\n" << note;
        }

        struct Pair { const wchar_t* s; double v; };
        for (Pair p : std::initializer_list<Pair>{ {L"Temperature", temp},
                                                   {L"Humidity",    humid},
                                                   {L"Pressure",    pressure},
                                                   {L"WindSpeed",   windSPD} })
        {
            log_utils::logReading(dataDate, p.s, p.v, loc);   // pass date + raw loc
            log_utils::anomalyCheck(p.s, p.v, loc);
        }
    })
    .wait();
}

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                             CLI  WRAPPER                                 ║
// ╚══════════════════════════════════════════════════════════════════════════╝
class WeatherCLI
{
    WeatherService svc_;

    void handlePast();
    void handleFuture();
    void handleStats();
    void handleCompare();

    static void banner() {
        std::wcout << L"+===========================+\n"
                   << L"  ISE Weather Project Final  \n"
                   << L"+===========================+\n"
                   << L"| you MUST look up data in  |\n"
                   << L"| app before using 3, 4     |\n"
                   << L"|                           |\n"
                   << L"| 1) Forecast (next 14 d)   |\n"
                   << L"| 2) Historical (past date) |\n"
                   << L"| 3) Stats (daily averages) |\n"
                   << L"| 4) Compare two locations  |\n"
                   << L"| 5) Exit                   |\n";
    }
public:
    void run();
};

void WeatherCLI::handlePast()
{
    std::wstring date, loc;
    std::wcout << L"Date (YYYY-MM-DD): "; std::wcin >> date; std::wcin.ignore();
    std::tm tm{};
    if (!util::parseISODate(date, tm) || util::toTimeT(tm) >= util::todayMidnight()) 
    {
        std::wcerr << L"Must be a past date.\n"; return;
    }
    std::wcout << L"Location (city or lat,lon): "; std::getline(std::wcin, loc);
    svc_.request(loc, date, false);
}

void WeatherCLI::handleFuture()
{
    std::wstring date, loc;
    std::wcout << L"Forecast date (YYYY-MM-DD): "; std::wcin >> date; std::wcin.ignore();
    std::tm tm{};
    if (!util::parseISODate(date, tm)) { std::wcerr << L"Bad format.\n"; return; }
    time_t tgt = util::toTimeT(tm), today = util::todayMidnight();
    if (tgt < today || tgt > today + 14 * 86400) {
        std::wcerr << L"Must be within next 14 days.\n"; return;
    }
    std::wcout << L"Location: "; std::getline(std::wcin, loc);
    svc_.request(loc, date, true);
}

void WeatherCLI::handleStats()
{
    std::wstring date;
    std::wcout << L"Date to summarise (YYYY-MM-DD): "; std::wcin >> date; std::wcin.ignore();
    stats::DayStats ds = stats::computeDay(date);
    stats::printDayAverages(ds);
}

void WeatherCLI::handleCompare()
{
    std::wstring date, sensor, locA, locB;
    std::wcout << L"Date (YYYY-MM-DD): "; std::wcin >> date; std::wcin.ignore();
    std::wcout << L"Sensor (Temperature/Humidity/Pressure/WindSpeed): ";
    std::getline(std::wcin, sensor);
    std::wcout << L"Location A: "; std::getline(std::wcin, locA);
    std::wcout << L"Location B: "; std::getline(std::wcin, locB);

    auto ds = stats::computeDay(date);
    double a, b;
    if (!stats::avgFor(ds, sensor, locA, a) || !stats::avgFor(ds, sensor, locB, b)) 
    {
        std::wcerr << L"Missing data for one or both locations.\n"; return;
    }

    std::wcout << L"\n" << sensor << L" on " << date << L":\n"
               << L"  " << locA << L" → " << a << L"\n"
               << L"  " << locB << L" → " << b << L"\n"
               << L"  Δ = " << (a - b) << L'\n';
}

void WeatherCLI::run()
{
    int choice = 0;
    while (true) 
    {
        banner();
        std::wcout << L"\nSelect option: ";
        if (!(std::wcin >> choice)) break; std::wcin.ignore();

        switch (choice) {
            case 1: handleFuture();  break;
            case 2: handlePast();    break;
            case 3: handleStats();   break;
            case 4: handleCompare(); break;
            case 5: std::wcout << L"Goodbye!\n"; return;
            default: std::wcerr << L"Unknown choice.\n";
        }
        std::wcout << L'\n';
    }
}

// ╔══════════════════════════════════════════════════════════════════════════╗
// ║                                   MAIN                                   ║
// ╚══════════════════════════════════════════════════════════════════════════╝
int main()
{
    std::locale::global(std::locale(""));
    WeatherCLI{}.run();
    return 0;
}
