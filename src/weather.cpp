#include "weather.h"

#include <wininet.h>

#include <cmath>
#include <cstdio>
#include <string>

#include "json.h"

#pragma comment(lib, "wininet.lib")

namespace {

std::wstring u8w(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::string w2u8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring trimW(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return s.substr(a, b - a);
}

std::wstring urlEncode(const std::string& s) {
    static const wchar_t* hex = L"0123456789ABCDEF";
    std::wstring out;
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out.push_back((wchar_t)c);
        } else {
            out.push_back(L'%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 15]);
        }
    }
    return out;
}

// WMO 天气码 → 描述 / 图标种类（0 晴 1 少云 2 阴 3 雾 4 雨 5 雪 6 雷）
void weatherMapCode(int c, std::wstring& desc, int& kind) {
    if (c == 0) { desc = L"晴"; kind = 0; }
    else if (c == 1) { desc = L"晴间多云"; kind = 1; }
    else if (c == 2) { desc = L"多云"; kind = 1; }
    else if (c == 3) { desc = L"阴"; kind = 2; }
    else if (c == 45 || c == 48) { desc = L"雾"; kind = 3; }
    else if (c >= 51 && c <= 57) { desc = L"毛毛雨"; kind = 4; }
    else if (c >= 61 && c <= 65) { desc = L"雨"; kind = 4; }
    else if (c == 66 || c == 67) { desc = L"冻雨"; kind = 4; }
    else if (c >= 71 && c <= 77) { desc = L"雪"; kind = 5; }
    else if (c >= 80 && c <= 82) { desc = L"阵雨"; kind = 4; }
    else if (c == 85 || c == 86) { desc = L"阵雪"; kind = 5; }
    else if (c >= 95) { desc = L"雷阵雨"; kind = 6; }
    else { desc = L"多云"; kind = 1; }
}

struct HttpRes {
    std::string body;
    int status = 0;
    bool timeout = false;
    bool netFail = false;
};
HttpRes httpGetEx(const std::wstring& url, const std::atomic<bool>* cancel = nullptr) {
    HttpRes r;
    if (cancel && !cancel->load()) {
        r.netFail = true;
        return r;
    }
    HINTERNET net = InternetOpenW(L"Wisland/1.0", INTERNET_OPEN_TYPE_PRECONFIG, nullptr, nullptr, 0);
    if (!net) {
        r.netFail = true;
        return r;
    }
    // 连接与接收超时收紧，并允许服务停止后在下一次检查点退出；避免天气线程拖住进程退出。
    int connectMs = 4000, recvMs = 6000;
    InternetSetOptionW(net, INTERNET_OPTION_CONNECT_TIMEOUT, &connectMs, sizeof(connectMs));
    InternetSetOptionW(net, INTERNET_OPTION_RECEIVE_TIMEOUT, &recvMs, sizeof(recvMs));
    HINTERNET req = InternetOpenUrlW(net, url.c_str(), nullptr, 0,
                                     INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (req) {
        DWORD code = 0, codeSz = sizeof(code);
        if (HttpQueryInfoW(req, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER, &code, &codeSz, nullptr))
            r.status = (int)code;
        char buf[4096];
        DWORD rd = 0;
        for (;;) {
            if (cancel && !cancel->load()) {
                r.netFail = true;
                break;
            }
            if (!InternetReadFile(req, buf, sizeof(buf), &rd)) {
                DWORD e = GetLastError();
                if (e == ERROR_INTERNET_TIMEOUT || e == ERROR_INTERNET_OPERATION_CANCELLED || e == 12002) r.timeout = true;
                else r.netFail = true;
                break;
            }
            if (rd == 0) break;
            r.body.append(buf, rd);
            if (r.body.size() > 512 * 1024) break;
        }
        InternetCloseHandle(req);
    } else {
        DWORD e = GetLastError();
        if (e == ERROR_INTERNET_TIMEOUT || e == ERROR_INTERNET_CONNECTION_RESET || e == ERROR_INTERNET_NAME_NOT_RESOLVED ||
            e == ERROR_INTERNET_CANNOT_CONNECT || e == 12002)
            r.netFail = true;
        else
            r.netFail = true;
    }
    InternetCloseHandle(net);
    return r;
}
std::string httpGet(const std::wstring& url) { return httpGetEx(url).body; }
// 超时重试一次（对齐原版 weather.py 首次 TimeoutException 重试）；服务停止时不再重试
HttpRes httpGetRetryTimeout(const std::wstring& url, int* outStatus = nullptr,
                            const std::atomic<bool>* cancel = nullptr) {
    HttpRes r = httpGetEx(url, cancel);
    if (r.timeout && (!cancel || cancel->load())) {
        Sleep(400);
        r = httpGetEx(url, cancel);
    }
    if (outStatus) *outStatus = r.status;
    return r;
}
std::wstring httpErrText(const HttpRes& r, bool openWeather) {
    if (r.status == 401) return L"OpenWeather API Key 无效（新 Key 需等待最多 2 小时生效）";
    if (r.status == 404) return openWeather ? L"找不到该城市" : L"天气服务返回 404";
    if (r.status == 429) return L"请求过于频繁";
    if (r.status >= 400) return L"天气服务错误 HTTP " + std::to_wstring(r.status);
    if (r.timeout) return L"请求超时";
    return L"无法连接天气服务";
}

struct WeatherCity {
    std::wstring name;
    double lat = 0, lon = 0;
    std::wstring country;
    bool hasCoord = false;
};

struct WeatherSettings {
    std::string apiKey, units, lang;
    int intervalMin = 15;
};

// config: weather.cities（数组）；缺省退回 weather.city / weather.lat / weather.lon。
// 仅允许 UI 线程在 applyConfig() 阶段调用；后台线程只使用 Shared 中的不可变快照。
std::vector<WeatherCity> readCities(const Config* cfg) {
    std::vector<WeatherCity> out;
    if (!cfg) return out;
    js::Value snap = cfg->snapshot();
    const js::Value* arr = snap.path("weather.cities");
    if (arr && arr->type == js::Value::Type::Arr) {
        for (const auto& v : arr->arr) {
            if (v.type != js::Value::Type::Obj) continue;
            WeatherCity c;
            c.name = u8w(v.strOr("name", ""));
            c.country = u8w(v.strOr("country", ""));
            if (v.find("lat") && v.find("lon")) {
                c.lat = v.numOr("lat", 0);
                c.lon = v.numOr("lon", 0);
                c.hasCoord = true;
            }
            if (!c.name.empty()) out.push_back(c);
        }
    }
    if (out.empty()) {
        WeatherCity c;
        c.name = u8w(snap.strOr("weather.city", "萍乡"));
        if (c.name.empty()) c.name = L"萍乡";
        c.lat = snap.numOr("weather.lat", 27.62);
        c.lon = snap.numOr("weather.lon", 113.85);
        c.hasCoord = true;
        out.push_back(c);
    }
    return out;
}

WeatherSettings readSettings(const Config* cfg) {
    WeatherSettings s;
    if (!cfg) return s;
    js::Value snap = cfg->snapshot();
    s.apiKey = trimW(u8w(snap.strOr("weather.api_key", ""))) == L"" ? "" : w2u8(trimW(u8w(snap.strOr("weather.api_key", ""))));
    s.units = snap.strOr("weather.units", "");
    if (s.units.empty()) s.units = "metric";
    s.lang = snap.strOr("weather.lang", "");
    if (s.lang.empty()) s.lang = "zh_cn";
    s.intervalMin = (int)snap.numOr("weather.interval_min", 15);
    if (s.intervalMin < 5) s.intervalMin = 5;
    if (s.intervalMin > 120) s.intervalMin = 120;
    return s;
}

js::Value citiesToJson(const std::vector<WeatherCity>& cs) {
    js::Value arr;
    arr.type = js::Value::Type::Arr;
    for (const auto& c : cs) {
        js::Value o;
        o.type = js::Value::Type::Obj;
        o.set("name", js::Value::string(w2u8(c.name)));
        o.set("lat", js::Value::number(std::round(c.lat * 10000.0) / 10000.0));
        o.set("lon", js::Value::number(std::round(c.lon * 10000.0) / 10000.0));
        if (!c.country.empty()) o.set("country", js::Value::string(w2u8(c.country)));
        arr.arr.push_back(o);
    }
    return arr;
}

int owmIconToWmo(const std::string& icon) {
    // OpenWeatherMap 图标码 -> 原版 weather_glyph 对应的 WMO 图标码（供现有绘制函数复用）
    if (icon.size() < 2) return 3;
    const std::string p = icon.substr(0, 2);
    if (p == "01") return 0;              // 晴（日/夜由 isDay 决定）
    if (p == "02") return icon.size() >= 3 && icon[2] == 'd' ? 1 : 3;
    if (p == "03" || p == "04") return 3;
    if (p == "09") return 80;             // 阵雨 🌧
    if (p == "10") return 61;             // 日 🌦 / 夜 🌧
    if (p == "11") return 95;             // 雷 🌩
    if (p == "13") return 71;             // 雪 ❄
    if (p == "50") return 45;             // 雾 🌫
    return 3;
}

int owmIconRank(const std::string& icon) {
    if (icon.size() < 2) return 0;
    const std::string p = icon.substr(0, 2);
    if (p == "11") return 7;
    if (p == "13") return 6;
    if (p == "09" || p == "10") return 5;
    if (p == "50") return 3;
    if (p == "03" || p == "04") return 2;
    if (p == "02") return 1;
    return 0;
}

void owmDayKey(long long epoch, int tzOff, std::string& key, int& hour) {
    time_t local = (time_t)(epoch + (long long)tzOff);
    struct tm tmv {};
    gmtime_s(&tmv, &local);
    char buf[24];
    snprintf(buf, sizeof(buf), "%04d-%02d-%02d", tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
    key = buf;
    hour = tmv.tm_hour;
}

// 对齐原版 services/weather.py parse()：OpenWeatherMap /weather + /forecast
bool parseOpenWeather(const js::Value& cur, const js::Value* fc, const std::wstring& name, WeatherData& d) {
    if (cur.type != js::Value::Type::Obj) return false;
    // 错误响应 {"cod":"401",...} 或 cod != 200
    if (const js::Value* cod = cur.find("cod")) {
        if (cod->type == js::Value::Type::Str && cod->str != "200") return false;
        if (cod->type == js::Value::Type::Num && cod->num != 200.0) return false;
    }
    if (!cur.find("main") || !cur.find("weather")) return false;
    d = WeatherData();
    d.ok = true;
    d.city = name;
    if (d.city.empty()) d.city = u8w(cur.strOr("name", ""));
    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    wchar_t tb[16];
    swprintf(tb, 16, L"%02d:%02d", lt.wHour, lt.wMinute);
    d.updated = tb;

    std::string icon;
    const js::Value* w = cur.path("weather");
    if (w && w->type == js::Value::Type::Arr && !w->arr.empty() && w->arr[0].type == js::Value::Type::Obj) {
        const auto& w0 = w->arr[0];
        std::string desc = w0.strOr("description", "");
        if (desc.empty()) desc = w0.strOr("main", "");
        d.desc = u8w(desc);
        icon = w0.strOr("icon", "");
    }
    d.code = owmIconToWmo(icon);
    d.isDay = icon.size() >= 3 ? icon[2] != 'n' : true;

    const js::Value* main = cur.path("main");
    if (main) {
        d.temp = main->numOr("temp", 0);
        d.feels = main->numOr("feels_like", 0);
        d.humidity = main->numOr("humidity", 0);
        d.pressure = main->numOr("pressure", 0);
    }
    const js::Value* wind = cur.path("wind");
    if (wind) {
        d.wind = wind->numOr("speed", 0);
        d.windDir = wind->numOr("deg", 0);
    }
    d.vis = cur.numOr("visibility", 0) / 1000.0;
    if (const js::Value* cl = cur.path("clouds")) d.cloud = cl->numOr("all", 0);
    const int tzCur = (int)cur.numOr("timezone", 0);
    const js::Value* sys = cur.path("sys");
    long long sunrise = sys ? (long long)sys->numOr("sunrise", 0) : 0;
    long long sunset = sys ? (long long)sys->numOr("sunset", 0) : 0;
    if (sunrise > 0) d.sunriseMin = (int)(((sunrise + tzCur) % 86400 + 86400) % 86400 / 60);
    if (sunset > 0) d.sunsetMin = (int)(((sunset + tzCur) % 86400 + 86400) % 86400 / 60);

    if (!fc) return true;
    if (fc->type != js::Value::Type::Obj) return true;
    const js::Value* city = fc->path("city");
    int tz = city ? (int)city->numOr("timezone", tzCur) : tzCur;
    if (city && city->find("timezone")) tz = (int)city->numOr("timezone", 0);
    const js::Value* items = fc->path("list");
    if (!items || items->type != js::Value::Type::Arr) return true;

    struct DayAgg {
        std::string key;
        bool hasMin = false, hasMax = false;
        double mn = 0, mx = 0, pop = 0;
        std::vector<std::string> icons;
    };
    std::vector<DayAgg> days;
    auto dayFor = [&](const std::string& key) -> DayAgg& {
        for (auto& x : days)
            if (x.key == key) return x;
        DayAgg a;
        a.key = key;
        days.push_back(a);
        return days.back();
    };
    for (size_t idx = 0; idx < items->arr.size(); ++idx) {
        const auto& it = items->arr[idx];
        if (it.type != js::Value::Type::Obj) continue;
        const js::Value* dtv = it.find("dt");
        if (!dtv || dtv->type != js::Value::Type::Num) continue;
        long long dt = (long long)dtv->num;
        std::string key;
        int hour = 0;
        owmDayKey(dt, tz, key, hour);
        DayAgg& a = dayFor(key);
        const js::Value* mm = it.path("main");
        double t = mm ? mm->numOr("temp", 0) : 0;
        double lo = mm && mm->find("temp_min") ? mm->numOr("temp_min", t) : t;
        double hi = mm && mm->find("temp_max") ? mm->numOr("temp_max", t) : t;
        if (!a.hasMin || lo < a.mn) { a.mn = lo; a.hasMin = true; }
        if (!a.hasMax || hi > a.mx) { a.mx = hi; a.hasMax = true; }
        double pop = it.numOr("pop", 0.0);
        if (pop > a.pop) a.pop = pop;
        std::string ic;
        const js::Value* iw = it.path("weather");
        if (iw && iw->type == js::Value::Type::Arr && !iw->arr.empty() && iw->arr[0].type == js::Value::Type::Obj)
            ic = iw->arr[0].strOr("icon", "");
        if (!ic.empty()) {
            if (hour >= 6 && hour <= 21) a.icons.push_back(ic);
            else if (a.icons.empty()) a.icons.push_back(ic);
        }
        if (idx < 8) {
            WeatherHour h;
            h.hour = hour;
            h.temp = t;
            h.code = owmIconToWmo(ic);
            h.isDay = ic.size() >= 3 ? ic[2] != 'n' : (hour >= 6 && hour < 18);
            h.pop = pop * 100.0;
            d.hourly.push_back(h);
        }
    }
    // 今天的全天最低/最高 = 当前观测值与预报剩余的今天时段合并
    SYSTEMTIME now{};
    GetLocalTime(&now);
    char today[24];
    snprintf(today, sizeof(today), "%04d-%02d-%02d", now.wYear, now.wMonth, now.wDay);
    for (auto& a : days) {
        if (a.key == today) {
            double curLo = main ? main->numOr("temp_min", d.temp) : d.temp;
            double curHi = main ? main->numOr("temp_max", d.temp) : d.temp;
            double vals[3] = {d.temp, curLo, curHi};
            for (double v : vals) {
                if (!a.hasMin || v < a.mn) { a.mn = v; a.hasMin = true; }
                if (!a.hasMax || v > a.mx) { a.mx = v; a.hasMax = true; }
            }
            break;
        }
    }
    for (size_t di = 0; di < days.size() && di < 8; ++di) {
        WeatherDay wd;
        wd.tmin = days[di].mn;
        wd.tmax = days[di].mx;
        wd.pop = days[di].pop * 100.0;
        std::string pick;
        if (!days[di].icons.empty()) {
            // 众数；雷/雪/雨出现 >=2 次时选更坏的天气
            std::vector<std::pair<std::string, int>> cnt;
            for (const auto& ic : days[di].icons) {
                std::string p = ic.substr(0, 2);
                bool found = false;
                for (auto& kv : cnt)
                    if (kv.first == p) { ++kv.second; found = true; break; }
                if (!found) cnt.push_back({p, 1});
            }
            std::string common = cnt[0].first;
            int bestN = 0;
            std::string worst = cnt[0].first;
            int worstRank = -1, worstN = 0;
            for (const auto& kv : cnt) {
                if (kv.second > bestN) { bestN = kv.second; common = kv.first; }
                int r = owmIconRank(kv.first);
                if (r > worstRank || (r == worstRank && kv.second > worstN)) {
                    worstRank = r; worstN = kv.second; worst = kv.first;
                }
            }
            pick = (owmIconRank(worst) >= 5 && worstN >= 2) ? worst : common;
        }
        wd.code = pick.empty() ? 3 : owmIconToWmo(pick + "d");
        if (di == 0) {
            wchar_t b1[8], b2[8];
            if (d.sunriseMin >= 0) {
                swprintf(b1, 8, L"%02d:%02d", d.sunriseMin / 60, d.sunriseMin % 60);
                wd.sunrise = b1;
            }
            if (d.sunsetMin >= 0) {
                swprintf(b2, 8, L"%02d:%02d", d.sunsetMin / 60, d.sunsetMin % 60);
                wd.sunset = b2;
            }
        }
        d.daily.push_back(wd);
    }
    if (!d.daily.empty()) {
        d.tmax = d.daily[0].tmax;
        d.tmin = d.daily[0].tmin;
    } else {
        d.tmax = main ? main->numOr("temp_max", d.temp) : d.temp;
        d.tmin = main ? main->numOr("temp_min", d.temp) : d.temp;
    }
    return true;
}

}  // namespace

struct Weather::Shared {
    // 后台线程只读取不可变快照，不保存 Config*，避免配置对象销毁后的悬空访问。
    WeatherSettings settings;
    std::vector<WeatherCity> cities;
    bool citiesDirty = false;
    uint64_t configGen = 0;
    std::atomic<bool> run{false};
    std::atomic<bool> want{false};
    // 手动刷新代数：request() 递增 reqSeq；循环线程每完成一轮 fetchAll 把该轮起始代数写入 doneSeq。
    std::atomic<uint64_t> reqSeq{0};
    std::atomic<uint64_t> doneSeq{0};
    std::mutex mu;
    std::vector<WeatherData> list;
    std::wstring msg;
    int msgVer = 0;
    std::wstring lastGeoErr;
    // 待处理操作（UI 线程投递，循环线程处理共享快照；持久化由 UI 线程 flushConfig 完成）
    std::wstring pendingAdd;
    int pendingRemove = -1;
    int pendingDefault = -1;
    ULONGLONG lastAt = 0;
};

Weather::Weather() : sh_(std::make_shared<Shared>()) {}
Weather::~Weather() { stop(); }

void Weather::applyConfig(const Config* cfg) {
    auto cs = readCities(cfg);
    auto ss = readSettings(cfg);
    {
        std::lock_guard<std::mutex> g(sh_->mu);
        sh_->settings = std::move(ss);
        sh_->cities = std::move(cs);
        ++sh_->configGen;
    }
    sh_->want = true;
}

void Weather::flushConfig(Config* cfg) {
    if (!cfg) return;
    std::vector<WeatherCity> cs;
    {
        std::lock_guard<std::mutex> g(sh_->mu);
        if (!sh_->citiesDirty) return;
        cs = sh_->cities;
        sh_->citiesDirty = false;
    }
    cfg->setWeatherCities(citiesToJson(cs));
}

void Weather::start(Config* cfg) {
    applyConfig(cfg);
    if (sh_->run.exchange(true)) return;
    if (worker_.joinable()) worker_.join();
    auto sh = sh_;
    worker_ = std::thread([sh] { loop(sh); });
}

void Weather::stop() {
    sh_->run = false;
    sh_->want = true;
    if (worker_.joinable()) worker_.join();
}

void Weather::request() {
    sh_->reqSeq.fetch_add(1);
    sh_->want = true;
}

bool Weather::refreshing() const {
    return sh_->doneSeq.load() != sh_->reqSeq.load();
}

void Weather::setMessage(Shared& st, const std::wstring& s) {
    std::lock_guard<std::mutex> g(st.mu);
    st.msg = s;
    ++st.msgVer;
}

std::vector<WeatherData> Weather::snapshotAll() {
    std::lock_guard<std::mutex> g(sh_->mu);
    return sh_->list;
}

std::wstring Weather::message(int* ver) {
    std::lock_guard<std::mutex> g(sh_->mu);
    if (ver) *ver = sh_->msgVer;
    return sh_->msg;
}

void Weather::addCity(const std::wstring& query) {
    std::wstring q = trimW(query);
    if (q.empty()) {
        setMessage(*sh_, L"请输入城市名");
        return;
    }
    {
        std::lock_guard<std::mutex> g(sh_->mu);
        sh_->pendingAdd = q;
    }
    sh_->want = true;
}

void Weather::removeCity(int index) {
    std::lock_guard<std::mutex> g(sh_->mu);
    sh_->pendingRemove = index;
    sh_->want = true;
}

void Weather::makeDefault(int index) {
    std::lock_guard<std::mutex> g(sh_->mu);
    sh_->pendingDefault = index;
    sh_->want = true;
}

int Weather::geocode(Shared& st, const std::wstring& query, double& lat, double& lon, std::wstring& country) {
    std::wstring q = trimW(query);
    st.lastGeoErr.clear();
    if (q.empty() || !st.run.load()) return 0;
    WeatherSettings settings;
    {
        std::lock_guard<std::mutex> g(st.mu);
        settings = st.settings;
    }
    auto r4 = [](double v) { return std::round(v * 10000.0) / 10000.0; };
    std::string key = settings.apiKey;
    // 原版 add_city：配置了 OpenWeather Key 时走 OWM /geo/1.0/direct
    if (!key.empty()) {
        std::wstring url = L"https://api.openweathermap.org/geo/1.0/direct?q=" + urlEncode(w2u8(q)) +
                           L"&limit=1&appid=" + urlEncode(key);
        HttpRes hr = httpGetEx(url, &st.run);
        if (!st.run.load()) return 2;
        if (hr.status >= 400 || hr.body.empty()) {
            st.lastGeoErr = httpErrText(hr, true);
            return 2;
        }
        js::Value root = js::Value::parse(hr.body);
        if (root.type == js::Value::Type::Obj) {  // OWM 错误体 {"cod":"401",...}
            const std::string cod = root.strOr("cod", "");
            st.lastGeoErr = cod == "401" ? L"OpenWeather API Key 无效（新 Key 需等待最多 2 小时生效）"
                                       : L"天气服务错误 HTTP " + u8w(cod);
            return 2;
        }
        if (root.type != js::Value::Type::Arr || root.arr.empty()) return 0;
        const auto& g = root.arr[0];
        if (g.type != js::Value::Type::Obj) return 0;
        lat = r4(g.numOr("lat", 0));
        lon = r4(g.numOr("lon", 0));
        country = u8w(g.strOr("country", ""));
        return 1;
    }

    // 无 Key：Open-Meteo GeoNames 中文库对「市」级名称覆盖有限，按原版 _geocode：
    // 同时尝试 原名 / 补市 / 去市，按 (人口, 行政级别) 选真正城市；仍不理想时 Photon(OSM) 兜底。
    bool hasCjk = false;
    for (wchar_t c : q)
        if (c >= 0x4E00 && c <= 0x9FFF) { hasCjk = true; break; }
    std::vector<std::wstring> variants{q};
    if (hasCjk) {
        auto endsWith = [&](const wchar_t* suf) {
            size_t n = wcslen(suf);
            return q.size() >= n && q.compare(q.size() - n, n, suf) == 0;
        };
        if (endsWith(L"市") && q.size() > 2) variants.push_back(q.substr(0, q.size() - 1));
        else if (!endsWith(L"市") && !endsWith(L"县") && !endsWith(L"区") && !endsWith(L"镇"))
            variants.push_back(q + L"市");
    }
    auto codeRank = [](const std::string& fc) -> int {
        if (fc == "PPLC") return 5;
        if (fc == "PPLA") return 4;
        if (fc == "PPLA2") return 3;
        if (fc == "PPLA3") return 2;
        if (fc == "PPLA4") return 1;
        return 0;
    };
    struct Best {
        bool has = false;
        double lat = 0, lon = 0;
        std::wstring cc;
        double pop = 0;
        int cr = 0;
    } best;
    auto better = [&](double pop, int cr) {
        if (!best.has || pop > best.pop || (pop == best.pop && cr > best.cr)) return true;
        return false;
    };
    auto isStrong = [](double pop, const std::string& fc) {
        return pop >= 500000.0 || fc == "PPLC" || fc == "PPLA";
    };
    bool lastNetErr = false;
    std::wstring lastErrText;
    bool haveBestStrong = false;
    for (const auto& v : variants) {
        if (!st.run.load()) return 2;
        std::wstring url = L"https://geocoding-api.open-meteo.com/v1/search?name=" + urlEncode(w2u8(v)) +
                           L"&count=10&language=zh&format=json";
        HttpRes hr = httpGetEx(url, &st.run);
        if (!st.run.load()) return 2;
        if (hr.status >= 400 || hr.body.empty()) {
            lastNetErr = true;
            lastErrText = httpErrText(hr, false);
            break;
        }
        js::Value root = js::Value::parse(hr.body);
        if (root.type != js::Value::Type::Obj) continue;
        const js::Value* res = root.path("results");
        if (res && res->type == js::Value::Type::Arr) {
            for (const auto& g : res->arr) {
                if (g.type != js::Value::Type::Obj) continue;
                if (!g.find("latitude") || !g.find("longitude")) continue;
                double pop = g.numOr("population", 0);
                std::string fc = g.strOr("feature_code", "");
                int cr = codeRank(fc);
                if (better(pop, cr)) {
                    best.has = true;
                    best.lat = g.numOr("latitude", 0);
                    best.lon = g.numOr("longitude", 0);
                    best.cc = u8w(g.strOr("country_code", ""));
                    best.pop = pop;
                    best.cr = cr;
                }
                if (isStrong(pop, fc)) haveBestStrong = true;
            }
        }
        if (haveBestStrong) break;
    }
    if (haveBestStrong && best.has) {
        lat = r4(best.lat);
        lon = r4(best.lon);
        country = best.cc;
        return 1;
    }
    // Photon 兜底：优先 place=city/town，其次县/区；避免命中同名火车站、学校等 POI
    auto endsWithAny = [&](const std::wstring& s, const std::vector<std::wstring>& suf) {
        for (const auto& x : suf)
            if (s.size() >= x.size() && s.compare(s.size() - x.size(), x.size(), x) == 0) return true;
        return false;
    };
    auto stripShi = [&](std::wstring s) {
        if (!s.empty() && s.back() == L'市') s.pop_back();
        return s;
    };
    for (const auto& v : variants) {
        if (!st.run.load()) return 2;
        std::wstring url = L"https://photon.komoot.io/api/?q=" + urlEncode(w2u8(v)) + L"&limit=10";
        HttpRes hr = httpGetEx(url, &st.run);
        if (!st.run.load()) return 2;
        if (hr.status >= 400 || hr.body.empty()) {
            lastNetErr = true;
            if (lastErrText.empty()) lastErrText = httpErrText(hr, false);
            continue;
        }
        js::Value root = js::Value::parse(hr.body);
        if (root.type != js::Value::Type::Obj) continue;
        const js::Value* feats = root.path("features");
        if (!feats || feats->type != js::Value::Type::Arr) continue;
        struct PhCand {
            int exact = 0, vr = 0;
            double lat = 0, lon = 0;
            std::wstring cc;
        };
        std::vector<PhCand> cands;
        for (const auto& f : feats->arr) {
            if (f.type != js::Value::Type::Obj) continue;
            const js::Value* p = f.path("properties");
            if (!p || p->type != js::Value::Type::Obj) continue;
            if (p->strOr("osm_key", "") != "place") continue;
            const std::string ov = p->strOr("osm_value", "");
            int vr = 0;
            if (ov == "municipality") vr = 6;
            else if (ov == "city") vr = 5;
            else if (ov == "town") vr = 4;
            else if (ov == "county") vr = 3;
            else if (ov == "district") vr = 2;
            else if (ov == "state") vr = 1;
            if (vr <= 0) continue;
            const js::Value* geom = f.path("geometry");
            const js::Value* coords = geom ? geom->path("coordinates") : nullptr;
            if (!coords || coords->type != js::Value::Type::Arr || coords->arr.size() < 2) continue;
            if (coords->arr[0].type != js::Value::Type::Num || coords->arr[1].type != js::Value::Type::Num) continue;
            std::wstring pname = u8w(p->strOr("name", ""));
            bool exact = pname == q || pname == q + L"市" || pname == stripShi(q);
            std::wstring cc = u8w(p->strOr("countrycode", ""));
            if (cc.empty()) cc = u8w(p->strOr("country", ""));
            PhCand c;
            c.exact = exact ? 1 : 0;
            c.vr = vr;
            c.lon = coords->arr[0].num;
            c.lat = coords->arr[1].num;
            c.cc = cc;
            cands.push_back(c);
        }
        if (!cands.empty()) {
            const PhCand* bc = &cands[0];
            for (const auto& c : cands)
                if (c.exact > bc->exact || (c.exact == bc->exact && c.vr > bc->vr)) bc = &c;
            lat = r4(bc->lat);
            lon = r4(bc->lon);
            country = bc->cc;
            return 1;
        }
    }
    if (best.has) {
        lat = r4(best.lat);
        lon = r4(best.lon);
        country = best.cc;
        return 1;
    }
    if (lastNetErr) {
        st.lastGeoErr = lastErrText.empty() ? L"无法连接天气服务" : lastErrText;
        return 2;
    }
    return 0;
}

void Weather::loop(std::shared_ptr<Shared> sh) {
    Shared& st = *sh;
    while (st.run.load()) {
        bool doFetch = st.want.exchange(false);
        uint64_t cfgGen = 0;
        std::wstring add;
        int rm = -1, mk = -1;
        {
            std::lock_guard<std::mutex> g(st.mu);
            add = std::move(st.pendingAdd);
            st.pendingAdd.clear();
            rm = st.pendingRemove;
            st.pendingRemove = -1;
            mk = st.pendingDefault;
            st.pendingDefault = -1;
            cfgGen = st.configGen;
        }
        if (!add.empty() && st.run.load()) {
            setMessage(st, L"正在查找 " + add + L"…");
            double lat = 0, lon = 0;
            std::wstring cc;
            int r = geocode(st, add, lat, lon, cc);
            if (!st.run.load()) break;
            if (r == 1) {
                std::vector<WeatherCity> cs;
                {
                    std::lock_guard<std::mutex> g(st.mu);
                    cs = st.cities;
                }
                WeatherCity c;
                c.name = add;
                c.lat = lat;
                c.lon = lon;
                c.country = cc;
                c.hasCoord = true;
                cs.push_back(c);
                {
                    std::lock_guard<std::mutex> g(st.mu);
                    st.cities = cs;
                    st.citiesDirty = true;
                }
                setMessage(st, cc.empty() ? (L"已添加 " + add) : (L"已添加 " + add + L"（" + cc + L"）"));
                doFetch = true;
            } else if (r == 0) {
                setMessage(st, L"找不到城市：" + add + L"（可试试英文名）");
            } else {
                setMessage(st, st.lastGeoErr.empty() ? L"查询失败：无法连接天气服务" : (L"查询失败：" + st.lastGeoErr));
            }
        }
        if (rm >= 0 && st.run.load()) {
            std::lock_guard<std::mutex> g(st.mu);
            if (rm < (int)st.cities.size() && st.cities.size() > 1) {
                st.cities.erase(st.cities.begin() + rm);
                st.citiesDirty = true;
                if (rm < (int)st.list.size() && st.list.size() > 1) st.list.erase(st.list.begin() + rm);
            }
            doFetch = true;
        }
        if (mk > 0 && st.run.load()) {
            std::lock_guard<std::mutex> g(st.mu);
            if (mk < (int)st.cities.size()) {
                WeatherCity c = st.cities[mk];
                st.cities.erase(st.cities.begin() + mk);
                st.cities.insert(st.cities.begin(), c);
                st.citiesDirty = true;
            }
            doFetch = true;
        }
        if (st.lastAt == 0) doFetch = true;
        if (doFetch && st.run.load()) {
            uint64_t seqAtFetch = st.reqSeq.load();
            fetchAll(st, cfgGen);
            st.lastAt = GetTickCount64();
            st.doneSeq.store(seqAtFetch);
        }
        // 空闲等待：按 weather.interval_min（5~120 分钟）到点刷新；期间请求或城市变更会提前唤醒
        WeatherSettings settings;
        {
            std::lock_guard<std::mutex> g(st.mu);
            settings = st.settings;
        }
        int mins = settings.intervalMin;
        if (mins < 5) mins = 5;
        if (mins > 120) mins = 120;
        const ULONGLONG interval = (ULONGLONG)mins * 60000ULL;
        for (int i = 0; i < 600 && st.run.load(); ++i) {
            Sleep(100);
            if (st.want.load()) break;
            if (GetTickCount64() - st.lastAt >= interval) {
                st.want = true;
                break;
            }
        }
    }
}

void Weather::fetchAll(Shared& st, uint64_t cfgGen) {
    std::vector<WeatherCity> cs;
    {
        std::lock_guard<std::mutex> g(st.mu);
        cs = st.cities;
    }
    std::vector<WeatherData> out;
    std::vector<WeatherData> old;
    {
        std::lock_guard<std::mutex> g(st.mu);
        old = st.list;
    }
    for (const auto& c : cs) {
        if (!st.run.load()) return;
        WeatherData d;
        if (fetchOne(st, c.name, c.lat, c.lon, c.hasCoord, d)) {
            out.push_back(d);
        } else {
            // 失败的城市保留上次成功的数据
            bool kept = false;
            for (const auto& o : old) {
                if (o.ok && o.city == c.name) {
                    WeatherData k = o;
                    k.error = d.error;
                    out.push_back(k);
                    kept = true;
                    break;
                }
            }
            if (!kept) {
                WeatherData bad;
                bad.ok = false;
                bad.city = c.name;
                bad.error = d.error;
                out.push_back(bad);
            }
        }
    }
    {
        std::lock_guard<std::mutex> g(st.mu);
        // 配置代次变化说明城市列表在请求期间已被更新，旧结果不得覆盖新状态。
        if (st.configGen != cfgGen) return;
        st.list = std::move(out);
    }
}

bool Weather::fetchOne(Shared& st, const std::wstring& name, double lat, double lon, bool hasCoord, WeatherData& d) {
    auto fail = [&](const std::wstring& e) {
        d = WeatherData();
        d.city = name;
        d.ok = false;
        d.error = e;
        return false;
    };
    if (!st.run.load()) return fail(L"已取消");
    WeatherSettings settings;
    {
        std::lock_guard<std::mutex> g(st.mu);
        settings = st.settings;
    }
    std::string key = settings.apiKey;
    if (!key.empty()) {
        std::string units = settings.units;
        if (units.empty()) units = "metric";
        std::string lang = settings.lang;
        if (lang.empty()) lang = "zh_cn";
        std::wstring loc;
        if (hasCoord) {
            wchar_t lb[96];
            swprintf(lb, 96, L"lat=%.4f&lon=%.4f", lat, lon);
            loc = lb;
        } else {
            loc = L"q=" + urlEncode(w2u8(name));
        }
        std::wstring common = loc + L"&appid=" + urlEncode(key) + L"&units=" + urlEncode(units) +
                              L"&lang=" + urlEncode(lang);
        HttpRes hr = httpGetRetryTimeout(L"https://api.openweathermap.org/data/2.5/weather?" + common, nullptr, &st.run);
        if (!st.run.load()) return fail(L"已取消");
        if (hr.status >= 400 || hr.body.empty()) return fail(httpErrText(hr, true));
        js::Value cur = js::Value::parse(hr.body);
        if (cur.type != js::Value::Type::Obj) return fail(L"天气数据解析失败");
        if (const js::Value* cod = cur.find("cod")) {
            std::string cs = cod->type == js::Value::Type::Str ? cod->str
                             : cod->type == js::Value::Type::Num ? std::to_string((int)cod->num) : "";
            if (!cs.empty() && cs != "200") {
                int st = atoi(cs.c_str());
                if (st == 401) return fail(L"OpenWeather API Key 无效（新 Key 需等待最多 2 小时生效）");
                if (st == 404) return fail(L"找不到该城市");
                if (st == 429) return fail(L"请求过于频繁");
                return fail(L"天气服务错误 HTTP " + std::to_wstring(st));
            }
        }
        // 对齐原版：forecast 失败只影响预报，不影响当前天气
        HttpRes fhr = httpGetEx(L"https://api.openweathermap.org/data/2.5/forecast?" + common, &st.run);
        if (!st.run.load()) return fail(L"已取消");
        js::Value fc;
        bool hasFc = false;
        if (fhr.status > 0 && fhr.status < 400 && !fhr.body.empty()) {
            fc = js::Value::parse(fhr.body);
            hasFc = fc.type == js::Value::Type::Obj;
        }
        if (!parseOpenWeather(cur, hasFc ? &fc : nullptr, name, d)) return fail(L"天气数据解析失败");
        d.city = name;
        d.error.clear();
        return true;
    }
    if (!hasCoord) {
        double la = 0, lo = 0;
        std::wstring cc;
        int gr = geocode(st, name, la, lo, cc);
        if (gr != 1) {
            if (gr == 2) return fail(st.lastGeoErr.empty() ? L"无法连接天气服务" : st.lastGeoErr);
            return fail(L"找不到城市：" + name);
        }
        lat = la;
        lon = lo;
    }
    wchar_t url[1200];
    swprintf(url, 1200,
             L"https://api.open-meteo.com/v1/forecast?latitude=%.4f&longitude=%.4f"
             L"&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,is_day,"
             L"wind_speed_10m,wind_direction_10m,surface_pressure,visibility,cloud_cover"
             L"&hourly=temperature_2m,weather_code,precipitation_probability,is_day"
             L"&daily=weather_code,temperature_2m_max,temperature_2m_min,"
             L"precipitation_probability_max,sunrise,sunset"
             L"&timezone=auto&forecast_days=8&wind_speed_unit=ms",
             lat, lon);

    HttpRes hr = httpGetRetryTimeout(url, nullptr, &st.run);
    if (!st.run.load()) return fail(L"已取消");
    if (hr.status >= 400 || hr.body.empty()) return fail(httpErrText(hr, false));
    std::string err;
    js::Value root = js::Value::parse(hr.body, &err);
    if (root.type != js::Value::Type::Obj) return fail(L"天气数据解析失败");

    d = WeatherData();
    d.ok = true;
    d.city = name;
    SYSTEMTIME lt{};
    GetLocalTime(&lt);
    wchar_t tb[16];
    swprintf(tb, 16, L"%02d:%02d", lt.wHour, lt.wMinute);
    d.updated = tb;

    const js::Value* cur = root.path("current");
    if (cur) {
        d.temp = cur->numOr("temperature_2m", 0);
        d.feels = cur->numOr("apparent_temperature", 0);
        d.humidity = cur->numOr("relative_humidity_2m", 0);
        d.wind = cur->numOr("wind_speed_10m", 0);
        d.windDir = cur->numOr("wind_direction_10m", 0);
        d.pressure = cur->numOr("surface_pressure", 0);
        d.vis = cur->numOr("visibility", 0) / 1000.0;
        d.cloud = cur->numOr("cloud_cover", 0);
        d.code = (int)cur->numOr("weather_code", 0);
        d.isDay = cur->numOr("is_day", 1) > 0.5;
    }
    int kind = 1;
    weatherMapCode(d.code, d.desc, kind);

    const js::Value* daily = root.path("daily");
    if (daily) {
        const js::Value* tmax = daily->path("temperature_2m_max");
        const js::Value* tmin = daily->path("temperature_2m_min");
        const js::Value* codes = daily->path("weather_code");
        const js::Value* pops = daily->path("precipitation_probability_max");
        const js::Value* sr = daily->path("sunrise");
        const js::Value* ss = daily->path("sunset");
        if (tmax && tmax->type == js::Value::Type::Arr) {
            const int n = (int)tmax->arr.size();
            for (int i = 0; i < n; ++i) {
                WeatherDay day;
                day.tmax = tmax->arr[i].num;
                if (tmin && i < (int)tmin->arr.size()) day.tmin = tmin->arr[i].num;
                if (codes && i < (int)codes->arr.size()) day.code = (int)codes->arr[i].num;
                if (pops && i < (int)pops->arr.size() && pops->arr[i].type == js::Value::Type::Num)
                    day.pop = pops->arr[i].num;
                if (sr && i < (int)sr->arr.size() && sr->arr[i].type == js::Value::Type::Str) {
                    const std::string& s = sr->arr[i].str;  // 2026-12-10T07:04
                    if (s.size() >= 16) day.sunrise = u8w(s.substr(11, 5));
                }
                if (ss && i < (int)ss->arr.size() && ss->arr[i].type == js::Value::Type::Str) {
                    const std::string& s = ss->arr[i].str;
                    if (s.size() >= 16) day.sunset = u8w(s.substr(11, 5));
                }
                d.daily.push_back(day);
            }
        }
        if (!d.daily.empty()) {
            d.tmax = d.daily[0].tmax;
            d.tmin = d.daily[0].tmin;
            if (!d.daily[0].sunrise.empty()) {
                int h = _wtoi(d.daily[0].sunrise.substr(0, 2).c_str());
                int m = _wtoi(d.daily[0].sunrise.substr(3, 2).c_str());
                d.sunriseMin = h * 60 + m;
            }
            if (!d.daily[0].sunset.empty()) {
                int h = _wtoi(d.daily[0].sunset.substr(0, 2).c_str());
                int m = _wtoi(d.daily[0].sunset.substr(3, 2).c_str());
                d.sunsetMin = h * 60 + m;
            }
        }
    }

    const js::Value* hourly = root.path("hourly");
    if (hourly) {
        const js::Value* hc = hourly->path("time");
        const js::Value* ht = hourly->path("temperature_2m");
        const js::Value* hcode = hourly->path("weather_code");
        const js::Value* hpop = hourly->path("precipitation_probability");
        const js::Value* hday = hourly->path("is_day");
        if (hc && hc->type == js::Value::Type::Arr) {
            int startIdx = -1;
            const int n = (int)hc->arr.size();
            for (int i = 0; i < n; ++i) {
                if (hc->arr[i].type != js::Value::Type::Str) continue;
                const std::string& s = hc->arr[i].str;  // 2026-12-10T16:00
                if (s.size() < 13) continue;
                if (_wtoi(u8w(s.substr(11, 2)).c_str()) >= lt.wHour) { startIdx = i; break; }
            }
            if (startIdx < 0) startIdx = 0;
            for (int k = 0; k < 8; ++k) {
                int i = startIdx + k;
                if (i >= n) break;
                if (ht && i < (int)ht->arr.size()) {
                    WeatherHour h;
                    h.hour = (i < (int)hc->arr.size() && hc->arr[i].type == js::Value::Type::Str)
                                 ? _wtoi(u8w(hc->arr[i].str.substr(11, 2)).c_str())
                                 : 0;
                    h.temp = ht->arr[i].num;
                    if (hcode && i < (int)hcode->arr.size()) h.code = (int)hcode->arr[i].num;
                    if (hpop && i < (int)hpop->arr.size() && hpop->arr[i].type == js::Value::Type::Num)
                        h.pop = hpop->arr[i].num;
                    if (hday && i < (int)hday->arr.size()) h.isDay = hday->arr[i].num > 0.5;
                    d.hourly.push_back(h);
                }
            }
        }
    }
    return true;
}