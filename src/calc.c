// calc.c — safe calculator for arithmetic, units, dates and currencies.
//
// The evaluator is a recursive-descent parser over numbers, operators and a
// fixed set of pure functions: no variables, code execution, locale-dependent
// parsing or shell. Quantities carry a small SI-style dimension vector so
// incompatible operations fail instead of silently mixing units. Currencies
// use built-in static reference rates unless KEPLER_CURRENCY_RATES overrides
// them (CODE=RATE pairs, where RATE is units of CODE per USD).
#include "calc.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CALC_MAX_EXPR 1024
#define CALC_MAX_NAME 32
#define CALC_MAX_ARGS 4
#define CALC_MAX_STR 64
#define CALC_RATE_MAX 16
#define CALC_DIM 6
#define CALC_PI 3.14159265358979323846

enum {
    CD_L = 0,    // length
    CD_M = 1,    // mass
    CD_T = 2,    // time
    CD_TEMP = 3, // temperature
    CD_DATA = 4, // information
    CD_CUR = 5   // currency
};

typedef struct {
    const char *name;
    double factor;
    double offset;
    int dim[CALC_DIM];
} CalcUnitDef;

typedef struct {
    double factor;
    double offset;
    int dim[CALC_DIM];
    char name[32];
    int currency;
} CalcUnit;

enum { CALC_NUM = 0, CALC_DATE = 1, CALC_STR = 2 };

typedef struct {
    int kind;
    double num;                 // scalar/base value; date = days since epoch
    int dim[CALC_DIM];
    int has_unit;
    CalcUnit unit;
    int is_delta;               // temperature difference, not absolute
    char str[CALC_MAX_STR];
} CalcValue;

typedef struct {
    const char *p;
    int failed;
    char err[160];
    char custom_codes[CALC_RATE_MAX][8];
    double custom_rates[CALC_RATE_MAX]; // units of CODE per USD
    int ncustom;
    int custom_env;
} CalcParser;

#define D_ZERO   {0, 0, 0, 0, 0, 0}
#define D_L      {1, 0, 0, 0, 0, 0}
#define D_M      {0, 1, 0, 0, 0, 0}
#define D_T      {0, 0, 1, 0, 0, 0}
#define D_TEMP   {0, 0, 0, 1, 0, 0}
#define D_DATA   {0, 0, 0, 0, 1, 0}
#define D_CUR    {0, 0, 0, 0, 0, 1}
#define D_AREA   {2, 0, 0, 0, 0, 0}
#define D_VOL    {3, 0, 0, 0, 0, 0}
#define D_SPEED  {1, 0, -1, 0, 0, 0}
#define D_PRESS  {-1, 1, -2, 0, 0, 0}
#define D_ENERGY {2, 1, -2, 0, 0, 0}
#define D_POWER  {2, 1, -3, 0, 0, 0}
#define D_FREQ   {0, 0, -1, 0, 0, 0}
#define UD(n, f, d) {n, f, 0.0, d}

// Factors are exact SI definitions or conventional approximations. Temperatures
// are affine: canonical Kelvin = raw*factor + offset.
static const CalcUnitDef g_units[] = {
    // Length
    UD("m", 1.0, D_L), UD("km", 1000.0, D_L), UD("cm", 0.01, D_L),
    UD("mm", 0.001, D_L), UD("um", 1e-6, D_L), UD("nm", 1e-9, D_L),
    UD("mi", 1609.344, D_L), UD("mile", 1609.344, D_L),
    UD("miles", 1609.344, D_L),
    UD("yd", 0.9144, D_L), UD("yard", 0.9144, D_L), UD("yards", 0.9144, D_L),
    UD("ft", 0.3048, D_L), UD("foot", 0.3048, D_L), UD("feet", 0.3048, D_L),
    UD("in", 0.0254, D_L), UD("inch", 0.0254, D_L), UD("inches", 0.0254, D_L),
    UD("nmi", 1852.0, D_L), UD("au", 149597870700.0, D_L),
    UD("ly", 9.4607304725808e15, D_L), UD("pc", 3.0856775814913673e16, D_L),
    // Mass
    UD("kg", 1.0, D_M), UD("g", 0.001, D_M), UD("mg", 1e-6, D_M),
    UD("ug", 1e-9, D_M), UD("lb", 0.45359237, D_M),
    UD("lbs", 0.45359237, D_M), UD("pound", 0.45359237, D_M),
    UD("pounds", 0.45359237, D_M), UD("oz", 0.028349523125, D_M),
    UD("ounce", 0.028349523125, D_M), UD("ounces", 0.028349523125, D_M),
    UD("st", 6.35029318, D_M), UD("stone", 6.35029318, D_M),
    UD("t", 1000.0, D_M), UD("tonne", 1000.0, D_M), UD("tonnes", 1000.0, D_M),
    // Time
    UD("s", 1.0, D_T), UD("sec", 1.0, D_T), UD("secs", 1.0, D_T),
    UD("second", 1.0, D_T), UD("seconds", 1.0, D_T),
    UD("ms", 1e-3, D_T), UD("us", 1e-6, D_T), UD("ns", 1e-9, D_T),
    UD("min", 60.0, D_T), UD("mins", 60.0, D_T), UD("minute", 60.0, D_T),
    UD("minutes", 60.0, D_T), UD("h", 3600.0, D_T), UD("hr", 3600.0, D_T),
    UD("hrs", 3600.0, D_T), UD("hour", 3600.0, D_T),
    UD("hours", 3600.0, D_T), UD("d", 86400.0, D_T), UD("day", 86400.0, D_T),
    UD("days", 86400.0, D_T), UD("week", 604800.0, D_T),
    UD("weeks", 604800.0, D_T), UD("year", 31557600.0, D_T),
    UD("years", 31557600.0, D_T),
    // Temperature
    {"C", 1.0, 273.15, D_TEMP}, {"degC", 1.0, 273.15, D_TEMP},
    {"celsius", 1.0, 273.15, D_TEMP},
    {"F", 5.0 / 9.0, 255.3722222222222, D_TEMP},
    {"degF", 5.0 / 9.0, 255.3722222222222, D_TEMP},
    {"fahrenheit", 5.0 / 9.0, 255.3722222222222, D_TEMP},
    {"K", 1.0, 0.0, D_TEMP}, {"kelvin", 1.0, 0.0, D_TEMP},
    // Information (bytes canonical)
    UD("B", 1.0, D_DATA), UD("byte", 1.0, D_DATA), UD("bytes", 1.0, D_DATA),
    UD("b", 0.125, D_DATA), UD("bit", 0.125, D_DATA), UD("bits", 0.125, D_DATA),
    UD("KB", 1e3, D_DATA), UD("MB", 1e6, D_DATA), UD("GB", 1e9, D_DATA),
    UD("TB", 1e12, D_DATA), UD("PB", 1e15, D_DATA),
    UD("KiB", 1024.0, D_DATA), UD("MiB", 1048576.0, D_DATA),
    UD("GiB", 1073741824.0, D_DATA), UD("TiB", 1099511627776.0, D_DATA),
    UD("Kbit", 125.0, D_DATA), UD("Mbit", 125000.0, D_DATA),
    UD("Gbit", 1.25e8, D_DATA),
    // Volume (cubic metres)
    UD("L", 1e-3, D_VOL), UD("l", 1e-3, D_VOL), UD("liter", 1e-3, D_VOL),
    UD("liters", 1e-3, D_VOL), UD("litre", 1e-3, D_VOL),
    UD("litres", 1e-3, D_VOL), UD("mL", 1e-6, D_VOL), UD("ml", 1e-6, D_VOL),
    UD("gal", 0.003785411784, D_VOL), UD("gallon", 0.003785411784, D_VOL),
    UD("gallons", 0.003785411784, D_VOL),
    UD("qt", 0.000946352946, D_VOL), UD("quart", 0.000946352946, D_VOL),
    UD("pt", 0.000473176473, D_VOL), UD("pint", 0.000473176473, D_VOL),
    UD("cup", 0.0002365882365, D_VOL), UD("cups", 0.0002365882365, D_VOL),
    UD("floz", 2.95735295625e-5, D_VOL),
    // Area
    UD("ha", 1e4, D_AREA), UD("hectare", 1e4, D_AREA),
    UD("hectares", 1e4, D_AREA), UD("acre", 4046.8564224, D_AREA),
    UD("acres", 4046.8564224, D_AREA),
    // Speed
    UD("mph", 0.44704, D_SPEED), UD("kph", 1000.0 / 3600.0, D_SPEED),
    UD("knot", 1852.0 / 3600.0, D_SPEED), UD("knots", 1852.0 / 3600.0, D_SPEED),
    UD("kn", 1852.0 / 3600.0, D_SPEED),
    // Angle (dimensionless, canonical radians)
    UD("rad", 1.0, D_ZERO), UD("radian", 1.0, D_ZERO),
    UD("radians", 1.0, D_ZERO), UD("deg", CALC_PI / 180.0, D_ZERO),
    UD("degree", CALC_PI / 180.0, D_ZERO),
    UD("degrees", CALC_PI / 180.0, D_ZERO),
    UD("grad", CALC_PI / 200.0, D_ZERO),
    UD("gradian", CALC_PI / 200.0, D_ZERO),
    UD("gradians", CALC_PI / 200.0, D_ZERO),
    UD("turn", 2.0 * CALC_PI, D_ZERO), UD("turns", 2.0 * CALC_PI, D_ZERO),
    // Pressure (Pascals)
    UD("Pa", 1.0, D_PRESS), UD("pascal", 1.0, D_PRESS),
    UD("pascals", 1.0, D_PRESS), UD("kPa", 1000.0, D_PRESS),
    UD("MPa", 1e6, D_PRESS), UD("bar", 1e5, D_PRESS),
    UD("mbar", 100.0, D_PRESS), UD("atm", 101325.0, D_PRESS),
    UD("psi", 6894.757293168, D_PRESS), UD("mmHg", 133.322387415, D_PRESS),
    UD("torr", 133.322368421, D_PRESS),
    // Energy (Joules)
    UD("J", 1.0, D_ENERGY), UD("joule", 1.0, D_ENERGY),
    UD("joules", 1.0, D_ENERGY), UD("kJ", 1000.0, D_ENERGY),
    UD("MJ", 1e6, D_ENERGY), UD("cal", 4.184, D_ENERGY),
    UD("kcal", 4184.0, D_ENERGY), UD("Wh", 3600.0, D_ENERGY),
    UD("kWh", 3.6e6, D_ENERGY), UD("eV", 1.602176634e-19, D_ENERGY),
    // Power (Watts)
    UD("W", 1.0, D_POWER), UD("watt", 1.0, D_POWER),
    UD("watts", 1.0, D_POWER), UD("kW", 1000.0, D_POWER),
    UD("MW", 1e6, D_POWER), UD("GW", 1e9, D_POWER),
    UD("hp", 745.6998715822702, D_POWER),
    // Frequency
    UD("Hz", 1.0, D_FREQ), UD("hertz", 1.0, D_FREQ),
    UD("kHz", 1e3, D_FREQ), UD("MHz", 1e6, D_FREQ),
    UD("GHz", 1e9, D_FREQ),
    // Currencies: static approximate reference rates (units per USD).
    // They are clearly tagged in results; override with KEPLER_CURRENCY_RATES.
    UD("USD", 1.0, D_CUR), UD("EUR", 1.0 / 0.92, D_CUR),
    UD("GBP", 1.0 / 0.79, D_CUR), UD("JPY", 1.0 / 150.0, D_CUR),
    UD("CNY", 1.0 / 7.2, D_CUR), UD("RUB", 1.0 / 90.0, D_CUR),
    UD("CAD", 1.0 / 1.36, D_CUR), UD("AUD", 1.0 / 1.52, D_CUR),
    UD("CHF", 1.0 / 0.88, D_CUR), UD("INR", 1.0 / 83.0, D_CUR),
    UD("SEK", 1.0 / 10.5, D_CUR), UD("NOK", 1.0 / 10.7, D_CUR),
    UD("PLN", 1.0 / 4.0, D_CUR), UD("TRY", 1.0 / 32.0, D_CUR),
    UD("UAH", 1.0 / 40.0, D_CUR),
};

static void calc_fail(CalcParser *c, const char *fmt, ...) {
    if (c->failed) return;
    c->failed = 1;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->err, sizeof c->err, fmt, ap);
    va_end(ap);
}

static void calc_skip(CalcParser *c) {
    while (isspace((unsigned char)*c->p)) c->p++;
}

static CalcValue zero_value(void) {
    CalcValue v;
    memset(&v, 0, sizeof v);
    v.kind = CALC_NUM;
    return v;
}

static int dims_zero(const int d[CALC_DIM]) {
    for (int i = 0; i < CALC_DIM; i++)
        if (d[i]) return 0;
    return 1;
}

static int dims_equal(const int a[CALC_DIM], const int b[CALC_DIM]) {
    for (int i = 0; i < CALC_DIM; i++)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int dims_pure_temp(const int d[CALC_DIM]) {
    for (int i = 0; i < CALC_DIM; i++)
        if (d[i] != (i == CD_TEMP ? 1 : 0)) return 0;
    return 1;
}

static int dims_pure_time(const int d[CALC_DIM]) {
    for (int i = 0; i < CALC_DIM; i++)
        if (d[i] != (i == CD_T ? 1 : 0)) return 0;
    return 1;
}

static int dims_pure_cur(const int d[CALC_DIM]) {
    for (int i = 0; i < CALC_DIM; i++)
        if (d[i] != (i == CD_CUR ? 1 : 0)) return 0;
    return 1;
}

static int append_txt(char *buf, size_t cap, const char *txt) {
    size_t n = strlen(buf), t = strlen(txt);
    if (n + t + 1 > cap) return -1;
    memcpy(buf + n, txt, t + 1);
    return 0;
}

static void fmt_number(double v, char *buf, size_t cap) {
    if (v == 0.0) v = 0.0;   // drop the sign of -0
    if (fabs(v) < 1e15 && v == trunc(v))
        snprintf(buf, cap, "%.0f", v);
    else
        snprintf(buf, cap, "%.12g", v);
}

// Canonical derived unit name for a dimension vector (m, kg, s, K, B, USD).
static int dims_name(const int d[CALC_DIM], char *out, size_t cap) {
    static const char *const sym[CALC_DIM] = {"m", "kg", "s", "K", "B", "USD"};
    char num[80] = "", den[80] = "";
    int nnum = 0, nden = 0;
    for (int i = 0; i < CALC_DIM; i++) {
        int e = d[i];
        if (!e) continue;
        char term[32];
        int ae = e < 0 ? -e : e;
        if (ae == 1) snprintf(term, sizeof term, "%s", sym[i]);
        else snprintf(term, sizeof term, "%s^%d", sym[i], ae);
        if (e > 0) {
            if (nnum && append_txt(num, sizeof num, "*") != 0) return -1;
            if (append_txt(num, sizeof num, term) != 0) return -1;
            nnum++;
        } else {
            if (nden && append_txt(den, sizeof den, "*") != 0) return -1;
            if (append_txt(den, sizeof den, term) != 0) return -1;
            nden++;
        }
    }
    out[0] = 0;
    if (!nnum && !nden) return 0;
    if (append_txt(out, cap, nnum ? num : "1") != 0) return -1;
    if (nden) {
        if (append_txt(out, cap, nden > 1 ? "/(" : "/") != 0) return -1;
        if (append_txt(out, cap, den) != 0) return -1;
        if (nden > 1 && append_txt(out, cap, ")") != 0) return -1;
    }
    return 0;
}

// ---- civil dates (proleptic Gregorian, years 1..9999) --------------------

static long long days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long long)era * 146097LL + (long long)doe - 719468LL;
}

static void civil_from_days(long long z, int *y, int *m, int *d) {
    z += 719468;
    int era = (int)((z >= 0 ? z : z - 146096) / 146097);
    unsigned doe = (unsigned)(z - (long long)era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int yy = (int)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned mp = (5 * doy + 2) / 153;
    unsigned dd = doy - (153 * mp + 2) / 5 + 1;
    unsigned mm = mp + (mp < 10 ? 3 : -9);
    *y = yy + (mm <= 2);
    *m = (int)mm;
    *d = (int)dd;
}

static int is_leap_year(int y) {
    return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
}

static int days_in_month(int y, int m) {
    static const int dm[12] = {31, 28, 31, 30, 31, 30,
                               31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) return 0;
    if (m == 2 && is_leap_year(y)) return 29;
    return dm[m - 1];
}

static int date_in_range(long long days) {
    return days >= days_from_civil(1, 1, 1) &&
           days <= days_from_civil(9999, 12, 31);
}

static int parse_iso_date(const char *s, long long *days, char *err,
                          size_t errcap) {
    if (!s || strlen(s) != 10 || s[4] != '-' || s[7] != '-' ||
        !isdigit((unsigned char)s[0]) || !isdigit((unsigned char)s[1]) ||
        !isdigit((unsigned char)s[2]) || !isdigit((unsigned char)s[3]) ||
        !isdigit((unsigned char)s[5]) || !isdigit((unsigned char)s[6]) ||
        !isdigit((unsigned char)s[8]) || !isdigit((unsigned char)s[9])) {
        snprintf(err, errcap, "invalid date (expected YYYY-MM-DD)");
        return -1;
    }
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 +
            (s[2] - '0') * 10 + (s[3] - '0');
    int m = (s[5] - '0') * 10 + (s[6] - '0');
    int d = (s[8] - '0') * 10 + (s[9] - '0');
    if (y < 1 || y > 9999 || m < 1 || m > 12 || d < 1 ||
        d > days_in_month(y, m)) {
        snprintf(err, errcap, "invalid calendar date '%s'", s);
        return -1;
    }
    *days = days_from_civil(y, (unsigned)m, (unsigned)d);
    return 0;
}

static void format_iso_date(long long days, char *buf, size_t cap) {
    int y = 0, m = 0, d = 0;
    civil_from_days(days, &y, &m, &d);
    snprintf(buf, cap, "%04d-%02d-%02d", y, m, d);
}

static int add_calendar_months(long long days, long long months,
                               long long *out) {
    int y = 0, m = 0, d = 0;
    civil_from_days(days, &y, &m, &d);
    long long total = (long long)y * 12 + (m - 1) + months;
    if (total < 0) return -1;
    long long ny = total / 12;
    int nm = (int)(total % 12) + 1;
    if (ny < 1 || ny > 9999) return -1;
    int lim = days_in_month((int)ny, nm);
    if (d > lim) d = lim;
    *out = days_from_civil((int)ny, (unsigned)nm, (unsigned)d);
    return 0;
}

// ---- units and currency table --------------------------------------------

static const CalcUnitDef *find_unit_def(const char *name) {
    size_t n = sizeof g_units / sizeof g_units[0];
    for (size_t i = 0; i < n; i++)
        if (!strcmp(g_units[i].name, name)) return &g_units[i];
    return NULL;
}

static int find_custom_rate(const CalcParser *c, const char *code) {
    for (int i = 0; i < c->ncustom; i++)
        if (!strcmp(c->custom_codes[i], code)) return i;
    return -1;
}

static int load_currency_env(CalcParser *c) {
    const char *env = getenv("KEPLER_CURRENCY_RATES");
    if (!env || !*env) return 0;
    c->custom_env = 1;
    const char *p = env;
    while (*p) {
        while (*p && (isspace((unsigned char)*p) || *p == ',' || *p == ';'))
            p++;
        if (!*p) break;
        const char *start = p;
        while (*p && *p != ',' && *p != ';' &&
               !isspace((unsigned char)*p))
            p++;
        size_t len = (size_t)(p - start);
        if (len == 0 || len >= 32) {
            calc_fail(c, "KEPLER_CURRENCY_RATES: bad entry");
            return -1;
        }
        char tok[32];
        memcpy(tok, start, len);
        tok[len] = 0;
        char *eq = strchr(tok, '=');
        if (!eq || eq == tok || !eq[1]) {
            calc_fail(c, "KEPLER_CURRENCY_RATES: bad entry '%s' (expected CODE=RATE)", tok);
            return -1;
        }
        *eq = 0;
        const char *code = tok;
        size_t clen = strlen(code);
        if (clen == 0 || clen > 7) {
            calc_fail(c, "KEPLER_CURRENCY_RATES: bad currency code '%s'", code);
            return -1;
        }
        for (const char *q = code; *q; q++) {
            if (!isupper((unsigned char)*q)) {
                calc_fail(c, "KEPLER_CURRENCY_RATES: currency code '%s' must be uppercase letters", code);
                return -1;
            }
        }
        errno = 0;
        char *end = NULL;
        double rate = strtod(eq + 1, &end);
        if (errno == ERANGE || end == eq + 1 || *end || !isfinite(rate) ||
            rate <= 0.0) {
            calc_fail(c, "KEPLER_CURRENCY_RATES: bad rate for %s", code);
            return -1;
        }
        int idx = find_custom_rate(c, code);
        if (idx < 0) {
            if (c->ncustom >= CALC_RATE_MAX) {
                calc_fail(c, "KEPLER_CURRENCY_RATES: too many rates (max %d)", CALC_RATE_MAX);
                return -1;
            }
            idx = c->ncustom++;
            snprintf(c->custom_codes[idx], sizeof c->custom_codes[idx], "%s", code);
        }
        c->custom_rates[idx] = rate;
    }
    return 0;
}

static void fill_unit(CalcUnit *out, const CalcUnitDef *d) {
    memset(out, 0, sizeof *out);
    out->factor = d->factor;
    out->offset = d->offset;
    memcpy(out->dim, d->dim, sizeof out->dim);
    snprintf(out->name, sizeof out->name, "%s", d->name);
    out->currency = dims_pure_cur(out->dim);
}

// Resolve a unit name (exact/symbol match). Returns 0 on success.
static int unit_lookup(CalcParser *c, const char *name, CalcUnit *out) {
    const CalcUnitDef *d = find_unit_def(name);
    if (!d) {
        int idx = find_custom_rate(c, name);
        if (idx < 0) return -1;
        memset(out, 0, sizeof *out);
        out->factor = 1.0 / c->custom_rates[idx];
        out->dim[CD_CUR] = 1;
        snprintf(out->name, sizeof out->name, "%s", name);
        out->currency = 1;
        return 0;
    }
    fill_unit(out, d);
    if (out->currency) {
        int idx = find_custom_rate(c, name);
        if (idx >= 0) out->factor = 1.0 / c->custom_rates[idx];
    }
    return 0;
}

// Display a value. Returns -1 if the output buffer is too small.
static int format_value(const CalcParser *c, const CalcValue *v, char *out,
                        size_t cap) {
    char buf[256];
    if (v->kind == CALC_STR) {
        return snprintf(out, cap, "%s", v->str) >= (int)cap ? -1 : 0;
    }
    if (v->kind == CALC_DATE) {
        char ds[32];
        format_iso_date((long long)llround(v->num), ds, sizeof ds);
        return snprintf(out, cap, "%s", ds) >= (int)cap ? -1 : 0;
    }
    char num[64];
    if (!v->has_unit && dims_zero(v->dim)) {
        fmt_number(v->num, num, sizeof num);
        if (snprintf(buf, sizeof buf, "%s", num) >= (int)sizeof buf) return -1;
    } else if (v->has_unit) {
        double off = v->is_delta ? 0.0 : v->unit.offset;
        double raw = (v->num - off) / v->unit.factor;
        fmt_number(raw, num, sizeof num);
        if (snprintf(buf, sizeof buf, "%s %s", num, v->unit.name) >=
            (int)sizeof buf)
            return -1;
    } else {
        char un[80];
        if (dims_name(v->dim, un, sizeof un) != 0) return -1;
        fmt_number(v->num, num, sizeof num);
        if (snprintf(buf, sizeof buf, "%s %s", num, un) >= (int)sizeof buf)
            return -1;
    }
    if (v->dim[CD_CUR] != 0) {
        const char *note = c->custom_env ? " (custom rates)" : " (static rates)";
        if (append_txt(buf, sizeof buf, note) != 0) return -1;
    }
    return snprintf(out, cap, "%s", buf) >= (int)cap ? -1 : 0;
}

// ---- lexer helpers --------------------------------------------------------

static int str_ieq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static int calc_ident(CalcParser *c, char *out, size_t cap) {
    calc_skip(c);
    if (!isalpha((unsigned char)*c->p) && *c->p != '_') return -1;
    size_t n = 0;
    while (isalnum((unsigned char)*c->p) || *c->p == '_') {
        if (n + 1 >= cap) {
            calc_fail(c, "name is too long");
            return -1;
        }
        out[n++] = *c->p++;
    }
    out[n] = 0;
    return 0;
}

static void calc_lower(const char *in, char *out, size_t cap) {
    size_t n = 0;
    for (; in[n] && n + 1 < cap; n++)
        out[n] = (char)tolower((unsigned char)in[n]);
    out[n] = 0;
}

static int parse_number(CalcParser *c, double *out) {
    errno = 0;
    char *end = NULL;
    double v = strtod(c->p, &end);
    if (end == c->p) {
        calc_fail(c, "bad number");
        return -1;
    }
    if (errno == ERANGE || !isfinite(v)) {
        calc_fail(c, "number out of range");
        return -1;
    }
    c->p = end;
    *out = v;
    return 0;
}

static int parse_unit_exp(CalcParser *c, int *exp) {
    calc_skip(c);
    if (*c->p == '^') c->p++;
    else {
        calc_fail(c, "expected '^' in unit exponent");
        return -1;
    }
    calc_skip(c);
    int neg = 0;
    if (*c->p == '+' || *c->p == '-') {
        neg = *c->p == '-';
        c->p++;
    }
    if (!isdigit((unsigned char)*c->p)) {
        calc_fail(c, "unit exponent must be an integer");
        return -1;
    }
    long v = 0;
    while (isdigit((unsigned char)*c->p)) {
        v = v * 10 + (*c->p - '0');
        if (v > 12) {
            calc_fail(c, "unit exponent is too large");
            return -1;
        }
        c->p++;
    }
    *exp = neg ? -(int)v : (int)v;
    return 0;
}

// Returns 0 when found (out/found=1), 1 when absent and not strict,
// -1 on error.
static int parse_unit_atom(CalcParser *c, int strict, CalcUnit *out,
                           int *found) {
    *found = 0;
    const char *save = c->p;
    char raw[CALC_MAX_NAME];
    if (calc_ident(c, raw, sizeof raw) != 0) {
        c->p = save;
        if (c->failed) return -1;
        if (strict) {
            calc_fail(c, "expected a unit");
            return -1;
        }
        return 1;
    }
    CalcUnit u;
    if (unit_lookup(c, raw, &u) != 0) {
        c->p = save;
        if (strict) {
            calc_fail(c, "unknown unit '%s'", raw);
            return -1;
        }
        return 1;
    }
    calc_skip(c);
    if (*c->p == '^') {
        int exp = 1;
        if (parse_unit_exp(c, &exp) != 0) return -1;
        if (exp != 1) {
            if (u.offset != 0.0) {
                calc_fail(c, "temperature unit cannot be raised to a power");
                return -1;
            }
            u.factor = pow(u.factor, exp);
            if (!isfinite(u.factor) || u.factor == 0.0) {
                calc_fail(c, "bad unit power");
                return -1;
            }
            for (int i = 0; i < CALC_DIM; i++) u.dim[i] *= exp;
            if (exp != 1) {
                char add[16];
                snprintf(add, sizeof add, "^%d", exp);
                if (append_txt(u.name, sizeof u.name, add) != 0) {
                    calc_fail(c, "unit name is too long");
                    return -1;
                }
            }
        }
    }
    *out = u;
    *found = 1;
    return 0;
}

// Parse a simple or compound unit expression (km/h, m/s^2, kg*m/s^2).
// Returns 0 when found, 1 for a missing non-strict suffix, -1 on error.
static int parse_unit_expr(CalcParser *c, int strict, CalcUnit *out) {
    CalcUnit cur;
    int found = 0;
    int rc = parse_unit_atom(c, strict, &cur, &found);
    if (rc != 0) return rc;
    for (;;) {
        const char *save = c->p;
        calc_skip(c);
        char op = *c->p;
        if (op != '*' && op != '/') {
            c->p = save;
            break;
        }
        const char *q = c->p + 1;
        while (isspace((unsigned char)*q)) q++;
        if (!isalpha((unsigned char)*q) && *q != '_') {
            c->p = save;
            break;
        }
        c->p++;
        CalcUnit rhs;
        int rfound = 0;
        rc = parse_unit_atom(c, strict, &rhs, &rfound);
        if (rc < 0) return -1;
        if (rc > 0 || !rfound) {
            c->p = save;
            break;
        }
        if (cur.offset != 0.0 || rhs.offset != 0.0) {
            calc_fail(c, "temperature units cannot be compounded");
            return -1;
        }
        if (op == '*') {
            cur.factor *= rhs.factor;
            for (int i = 0; i < CALC_DIM; i++) cur.dim[i] += rhs.dim[i];
        } else {
            if (rhs.factor == 0.0) {
                calc_fail(c, "bad unit expression");
                return -1;
            }
            cur.factor /= rhs.factor;
            for (int i = 0; i < CALC_DIM; i++) cur.dim[i] -= rhs.dim[i];
        }
        for (int i = 0; i < CALC_DIM; i++) {
            if (cur.dim[i] > 12 || cur.dim[i] < -12) {
                calc_fail(c, "unit exponent is too large");
                return -1;
            }
        }
        if (!isfinite(cur.factor) || cur.factor == 0.0) {
            calc_fail(c, "bad unit expression");
            return -1;
        }
        char add[40];
        snprintf(add, sizeof add, "%c%s", op, rhs.name);
        if (append_txt(cur.name, sizeof cur.name, add) != 0) {
            calc_fail(c, "unit expression is too long");
            return -1;
        }
        cur.offset = 0.0;
        cur.currency = dims_pure_cur(cur.dim);
    }
    *out = cur;
    (void)found;
    return 0;
}

static CalcValue parse_string(CalcParser *c) {
    CalcValue v = zero_value();
    v.kind = CALC_STR;
    c->p++;   // opening quote
    size_t n = 0;
    while (*c->p && *c->p != '"') {
        char ch = *c->p++;
        if (ch == '\\' && *c->p) {
            char e = *c->p++;
            if (e == 'n') ch = '\n';
            else if (e == 't') ch = '\t';
            else ch = e;
        }
        if (n + 1 >= sizeof v.str) {
            calc_fail(c, "string is too long");
            return zero_value();
        }
        v.str[n++] = ch;
    }
    if (*c->p != '"') {
        calc_fail(c, "unterminated string");
        return zero_value();
    }
    c->p++;
    v.str[n] = 0;
    return v;
}

// Parse a numeric literal optionally followed by a unit suffix. sign is +1
// for normal primaries and -1 for a signed affine temperature like "-40 C".
static CalcValue number_with_unit(CalcParser *c, double sign) {
    double n = 0;
    if (parse_number(c, &n) != 0) return zero_value();
    double raw = sign * n;
    CalcUnit u;
    int urc = parse_unit_expr(c, 0, &u);
    if (urc < 0) return zero_value();
    CalcValue v = zero_value();
    v.kind = CALC_NUM;
    if (urc == 1) {
        v.num = raw;
        return v;
    }
    v.num = raw * u.factor + u.offset;
    if (!isfinite(v.num)) {
        calc_fail(c, "number out of range");
        return zero_value();
    }
    memcpy(v.dim, u.dim, sizeof v.dim);
    v.has_unit = 1;
    v.unit = u;
    return v;
}

static int affine_literal_ahead(const CalcParser *c) {
    const char *p = c->p;
    if (*p++ != '-') return 0;
    while (isspace((unsigned char)*p)) p++;
    if (!isdigit((unsigned char)*p) &&
        !(*p == '.' && isdigit((unsigned char)p[1])))
        return 0;
    char *end = NULL;
    (void)strtod(p, &end);
    if (end == p) return 0;
    p = end;
    while (isspace((unsigned char)*p)) p++;
    if (!isalpha((unsigned char)*p) && *p != '_') return 0;
    char raw[CALC_MAX_NAME];
    size_t n = 0;
    while (isalnum((unsigned char)*p) || *p == '_') {
        if (n + 1 >= sizeof raw) return 0;
        raw[n++] = *p++;
    }
    raw[n] = 0;
    CalcUnit u;
    if (unit_lookup((CalcParser *)c, raw, &u) != 0) return 0;
    if (u.offset == 0.0) return 0;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '^') return 0;
    return 1;
}

// ---- value arithmetic -----------------------------------------------------

static CalcValue calc_add_sub(CalcParser *c, char op, const CalcValue *a,
                              const CalcValue *b) {
    if (a->kind != CALC_NUM || b->kind != CALC_NUM) {
        calc_fail(c, "dates and strings cannot be added or subtracted");
        return zero_value();
    }
    int at = dims_pure_temp(a->dim);
    int bt = dims_pure_temp(b->dim);
    int a_scalar = dims_zero(a->dim) && !a->has_unit;
    int b_scalar = dims_zero(b->dim) && !b->has_unit;
    int a_temp = at && a->has_unit;
    int b_temp = bt && b->has_unit;

    // Adding/subtracting a plain number to an absolute temperature acts as a
    // delta in that unit (20 C + 5 = 25 C).
    if (a_temp && b_scalar && (op == '+' || op == '-' || a->unit.offset != 0.0)) {
        CalcValue r = *a;
        double delta = b->num * a->unit.factor;
        r.num = op == '+' ? a->num + delta : a->num - delta;
        if (!isfinite(r.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return r;
    }
    if (a_scalar && b_temp && op == '+') {
        CalcValue r = *b;
        r.num = b->num + a->num * b->unit.factor;
        if (!isfinite(r.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return r;
    }
    if (!dims_equal(a->dim, b->dim)) {
        calc_fail(c, "unit mismatch: cannot %s %s and %s",
                  op == '+' ? "add" : "subtract",
                  a->has_unit ? a->unit.name : (a_scalar ? "a plain number" : "quantities"),
                  b->has_unit ? b->unit.name : (b_scalar ? "a plain number" : "quantities"));
        return zero_value();
    }
    if (at && bt) {
        int a_aff = a->has_unit && a->unit.offset != 0.0;
        int b_aff = b->has_unit && b->unit.offset != 0.0;
        CalcValue r = *a;
        if (!r.has_unit && b->has_unit) {
            r.unit = b->unit;
            r.has_unit = 1;
        }
        if (op == '+') {
            if (a_aff && b_aff) {
                calc_fail(c, "cannot add two absolute temperatures; use a temperature difference");
                return zero_value();
            }
            r.num = a->num + b->num;
            r.is_delta = !(a_aff || b_aff) && (a->is_delta || b->is_delta);
        } else {
            r.num = a->num - b->num;
            if (a_aff && b_aff) {
                r.is_delta = 1;
                if (r.has_unit) r.unit.offset = 0.0;
            } else if (a_aff) {
                r.is_delta = 0;
            } else if (b_aff) {
                r.is_delta = 1;
                if (r.has_unit) r.unit.offset = 0.0;
            } else {
                r.is_delta = a->is_delta || b->is_delta;
            }
        }
        if (!r.has_unit) r.is_delta = 0;
        if (!isfinite(r.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return r;
    }
    CalcValue r = *a;
    r.num = op == '+' ? a->num + b->num : a->num - b->num;
    if (!r.has_unit && b->has_unit) {
        r.unit = b->unit;
        r.has_unit = 1;
    }
    r.is_delta = 0;
    if (!isfinite(r.num)) {
        calc_fail(c, "result is not finite");
        return zero_value();
    }
    return r;
}

static CalcValue calc_mul_div(CalcParser *c, char op, const CalcValue *a,
                              const CalcValue *b) {
    if (a->kind != CALC_NUM || b->kind != CALC_NUM) {
        calc_fail(c, "dates and strings cannot be multiplied or divided");
        return zero_value();
    }
    int a_scalar = dims_zero(a->dim) && !a->has_unit;
    int b_scalar = dims_zero(b->dim) && !b->has_unit;
    if (op == '/' && b->num == 0.0) {
        calc_fail(c, "division by zero");
        return zero_value();
    }
    // Scaling an affine temperature multiplies its raw value, not Kelvin
    // (20 C * 2 = 40 C), keeping the unit's offset intact.
    if (op == '*' && a_scalar && b->has_unit &&
        dims_pure_temp(b->dim) && b->unit.offset != 0.0) {
        double raw = (b->num - b->unit.offset) / b->unit.factor;
        CalcValue r = *b;
        r.num = raw * a->num * b->unit.factor + b->unit.offset;
        if (!isfinite(r.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return r;
    }
    if (b_scalar && a->has_unit && dims_pure_temp(a->dim) &&
        a->unit.offset != 0.0) {
        double raw = (a->num - a->unit.offset) / a->unit.factor;
        CalcValue r = *a;
        r.num = (op == '*' ? raw * b->num : raw / b->num) *
                a->unit.factor + a->unit.offset;
        if (!isfinite(r.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return r;
    }
    int rd[CALC_DIM];
    for (int i = 0; i < CALC_DIM; i++) {
        rd[i] = op == '*' ? a->dim[i] + b->dim[i] : a->dim[i] - b->dim[i];
        if (rd[i] > 12 || rd[i] < -12) {
            calc_fail(c, "unit exponent is too large");
            return zero_value();
        }
    }
    double base = op == '*' ? a->num * b->num : a->num / b->num;
    if (!isfinite(base)) {
        calc_fail(c, "result is not finite");
        return zero_value();
    }
    CalcValue r = zero_value();
    r.num = base;
    memcpy(r.dim, rd, sizeof r.dim);
    if (op == '*') {
        if (a_scalar && b->has_unit) {
            r.unit = b->unit;
            r.has_unit = 1;
        } else if (b_scalar && a->has_unit) {
            r.unit = a->unit;
            r.has_unit = 1;
        }
    } else if (b_scalar && a->has_unit) {
        r.unit = a->unit;
        r.has_unit = 1;
    }
    if (r.has_unit && dims_pure_temp(rd) &&
        (a->is_delta || b->is_delta) && r.unit.offset == 0.0)
        r.is_delta = 1;
    return r;
}

// ---- expression grammar ---------------------------------------------------

static CalcValue calc_to(CalcParser *c);
static CalcValue calc_expr(CalcParser *c);
static CalcValue calc_unary(CalcParser *c);
static CalcValue calc_call(CalcParser *c, const char *name);

static CalcValue make_scalar(double v) {
    CalcValue r = zero_value();
    r.num = v;
    return r;
}

static CalcValue calc_primary(CalcParser *c) {
    calc_skip(c);
    if (*c->p == '(') {
        c->p++;
        CalcValue v = calc_to(c);
        if (c->failed) return zero_value();
        calc_skip(c);
        if (*c->p != ')') {
            calc_fail(c, "missing ')'");
            return zero_value();
        }
        c->p++;
        return v;
    }
    if (*c->p == '"') return parse_string(c);
    if (isdigit((unsigned char)*c->p) ||
        (*c->p == '.' && isdigit((unsigned char)c->p[1])))
        return number_with_unit(c, 1.0);
    char raw[CALC_MAX_NAME];
    if (calc_ident(c, raw, sizeof raw) != 0) {
        if (!c->failed) calc_fail(c, "expected a number, name or '('");
        return zero_value();
    }
    char lower[CALC_MAX_NAME];
    calc_lower(raw, lower, sizeof lower);
    calc_skip(c);
    if (*c->p == '(') return calc_call(c, lower);
    if (!strcmp(lower, "pi")) return make_scalar(CALC_PI);
    if (!strcmp(lower, "tau")) return make_scalar(2.0 * CALC_PI);
    if (!strcmp(lower, "e")) return make_scalar(2.71828182845904523536);
    CalcUnit u;
    if (unit_lookup(c, raw, &u) == 0) {
        if (u.offset != 0.0) {
            calc_fail(c, "temperature unit '%s' needs a number (e.g. 20 %s)",
                      raw, raw);
            return zero_value();
        }
        CalcValue v = zero_value();
        v.num = u.factor;
        memcpy(v.dim, u.dim, sizeof v.dim);
        v.has_unit = 1;
        v.unit = u;
        return v;
    }
    calc_fail(c, "unknown name '%s'", raw);
    return zero_value();
}

// primary with postfix '%' (divide by 100): 200*15% = 30.
static CalcValue calc_postfix(CalcParser *c) {
    CalcValue v = calc_primary(c);
    if (c->failed) return zero_value();
    for (;;) {
        calc_skip(c);
        if (*c->p != '%') break;
        if (v.kind != CALC_NUM || !dims_zero(v.dim) || v.has_unit) {
            calc_fail(c, "percent applies only to a plain number");
            return zero_value();
        }
        c->p++;
        v.num *= 0.01;
        if (!isfinite(v.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
    }
    return v;
}

static int unit_exponent(const CalcValue *v, int *ei) {
    if (v->kind != CALC_NUM || !dims_zero(v->dim) || v->has_unit) return -1;
    double er = v->num;
    if (!isfinite(er) || fabs(er - round(er)) > 1e-9 ||
        fabs(er) > 12.0)
        return -1;
    *ei = (int)llround(er);
    return 0;
}

static CalcValue calc_power(CalcParser *c) {
    CalcValue base = calc_postfix(c);
    if (c->failed) return zero_value();
    calc_skip(c);
    if (*c->p != '^') return base;
    c->p++;
    CalcValue exp = calc_unary(c);
    if (c->failed) return zero_value();
    if (exp.kind != CALC_NUM || !dims_zero(exp.dim) || exp.has_unit) {
        calc_fail(c, "exponent must be a plain number");
        return zero_value();
    }
    if (base.kind != CALC_NUM) {
        calc_fail(c, "cannot raise a date or string to a power");
        return zero_value();
    }
    int has_units = !dims_zero(base.dim) || base.has_unit;
    if (has_units) {
        int ei = 1;
        if (unit_exponent(&exp, &ei) != 0) {
            calc_fail(c, "unit exponent must be an integer between -12 and 12");
            return zero_value();
        }
        if (base.has_unit && base.unit.offset != 0.0) {
            calc_fail(c, "cannot raise an absolute temperature to a power");
            return zero_value();
        }
        CalcValue r = zero_value();
        r.num = pow(base.num, ei);
        if (!isfinite(r.num)) {
            calc_fail(c, "math domain error in '^'");
            return zero_value();
        }
        if (ei == 0) return r;   // dimensionless 1
        for (int i = 0; i < CALC_DIM; i++) {
            r.dim[i] = base.dim[i] * ei;
            if (r.dim[i] > 12 || r.dim[i] < -12) {
                calc_fail(c, "unit exponent is too large");
                return zero_value();
            }
        }
        if (base.has_unit) {
            r.unit = base.unit;
            r.unit.offset = 0.0;
            r.unit.factor = pow(base.unit.factor, ei);
            if (!isfinite(r.unit.factor) || r.unit.factor == 0.0) {
                calc_fail(c, "math domain error in '^'");
                return zero_value();
            }
            if (ei != 1) {
                char add[16];
                snprintf(add, sizeof add, "^%d", ei);
                if (append_txt(r.unit.name, sizeof r.unit.name, add) != 0) {
                    calc_fail(c, "unit name is too long");
                    return zero_value();
                }
            }
            r.unit.currency = dims_pure_cur(r.dim);
            r.has_unit = 1;
            if (dims_pure_temp(r.dim) && base.is_delta) r.is_delta = 1;
        }
        return r;
    }
    double rv = pow(base.num, exp.num);
    if (!isfinite(rv)) {
        calc_fail(c, "math domain error in '^'");
        return zero_value();
    }
    return make_scalar(rv);
}

static CalcValue calc_unary(CalcParser *c) {
    calc_skip(c);
    if (*c->p == '+') {
        c->p++;
        return calc_unary(c);
    }
    if (*c->p == '-') {
        if (affine_literal_ahead(c)) {
            c->p++;
            calc_skip(c);
            return number_with_unit(c, -1.0);
        }
        c->p++;
        CalcValue v = calc_unary(c);
        if (c->failed) return zero_value();
        if (v.kind != CALC_NUM) {
            calc_fail(c, "cannot negate a date or string");
            return zero_value();
        }
        v.num = -v.num;
        if (!isfinite(v.num)) {
            calc_fail(c, "result is not finite");
            return zero_value();
        }
        return v;
    }
    return calc_power(c);
}

static CalcValue calc_term(CalcParser *c) {
    CalcValue v = calc_unary(c);
    while (!c->failed) {
        calc_skip(c);
        char op = *c->p;
        if (op != '*' && op != '/') break;
        c->p++;
        CalcValue rhs = calc_unary(c);
        if (c->failed) return zero_value();
        v = calc_mul_div(c, op, &v, &rhs);
        if (c->failed) return zero_value();
    }
    return v;
}

static CalcValue calc_expr(CalcParser *c) {
    CalcValue v = calc_term(c);
    while (!c->failed) {
        calc_skip(c);
        char op = *c->p;
        if (op != '+' && op != '-') break;
        c->p++;
        CalcValue rhs = calc_term(c);
        if (c->failed) return zero_value();
        v = calc_add_sub(c, op, &v, &rhs);
        if (c->failed) return zero_value();
    }
    return v;
}

// Conversion has the lowest precedence: "10 km to mi". Parentheses are
// required to combine a conversion result with arithmetic.
static CalcValue calc_to(CalcParser *c) {
    CalcValue v = calc_expr(c);
    if (c->failed) return zero_value();
    const char *save = c->p;
    calc_skip(c);
    if (c->p[0] == 't' && c->p[1] == 'o' &&
        !isalnum((unsigned char)c->p[2]) && c->p[2] != '_') {
        c->p += 2;
        calc_skip(c);
        CalcUnit target;
        if (parse_unit_expr(c, 1, &target) != 0) return zero_value();
        if (c->failed) return zero_value();
        if (v.kind != CALC_NUM) {
            calc_fail(c, "only numeric values can be converted");
            return zero_value();
        }
        if (!dims_equal(v.dim, target.dim)) {
            calc_fail(c, "cannot convert between incompatible units");
            return zero_value();
        }
        if (dims_zero(target.dim) && !v.has_unit) {
            calc_fail(c, "cannot convert a plain number to a unit");
            return zero_value();
        }
        v.unit = target;
        v.has_unit = 1;
        if (v.is_delta) v.unit.offset = 0.0;
        return v;
    }
    c->p = save;
    return v;
}

// ---- functions and dates --------------------------------------------------

static int scalar_arg(CalcParser *c, const CalcValue *v, const char *name,
                      int allow_angle, double *out) {
    if (v->kind != CALC_NUM) {
        calc_fail(c, "%s() expects numeric arguments", name);
        return -1;
    }
    if (!dims_zero(v->dim)) {
        calc_fail(c, "%s() expects plain numbers without units", name);
        return -1;
    }
    if (v->has_unit && !allow_angle) {
        calc_fail(c, "%s() expects a plain number, not %s", name, v->unit.name);
        return -1;
    }
    *out = v->num;
    return 0;
}

static int value_as_date(CalcParser *c, const CalcValue *v, long long *days) {
    if (v->kind == CALC_DATE) {
        *days = (long long)llround(v->num);
        return 0;
    }
    if (v->kind == CALC_STR) {
        char e[96];
        if (parse_iso_date(v->str, days, e, sizeof e) == 0) return 0;
        calc_fail(c, "%s", e);
        return -1;
    }
    calc_fail(c, "expected a date string like \"2026-12-26\"");
    return -1;
}

static CalcValue date_value(long long days) {
    CalcValue r = zero_value();
    r.kind = CALC_DATE;
    r.num = (double)days;
    return r;
}

static CalcValue fn_date(CalcParser *c, CalcValue *args, int n) {
    if (n != 1) {
        calc_fail(c, "date() expects 1 argument, got %d", n);
        return zero_value();
    }
    long long days = 0;
    if (value_as_date(c, &args[0], &days) != 0) return zero_value();
    return date_value(days);
}

static CalcValue fn_date_add(CalcParser *c, CalcValue *args, int n) {
    if (n != 2 && n != 3) {
        calc_fail(c, "date_add() expects 2 or 3 arguments, got %d", n);
        return zero_value();
    }
    long long base = 0;
    if (value_as_date(c, &args[0], &base) != 0) return zero_value();
    if (n == 2) {
        const CalcValue *q = &args[1];
        if (q->kind != CALC_NUM || !dims_pure_time(q->dim)) {
            calc_fail(c, "date_add() expects a time quantity (e.g. 10 days)");
            return zero_value();
        }
        double days = q->num / 86400.0;
        if (!isfinite(days) || fabs(days - round(days)) > 1e-9) {
            calc_fail(c, "date_add() needs a whole number of days");
            return zero_value();
        }
        double rd = round(days);
        if (fabs(rd) > 4000000.0) {
            calc_fail(c, "date_add() offset is too large");
            return zero_value();
        }
        long long out = base + (long long)rd;
        if (!date_in_range(out)) {
            calc_fail(c, "date is out of range (years 1-9999)");
            return zero_value();
        }
        return date_value(out);
    }
    const CalcValue *narg = &args[1];
    const CalcValue *uarg = &args[2];
    if (narg->kind != CALC_NUM || !dims_zero(narg->dim) || narg->has_unit) {
        calc_fail(c, "date_add() needs a plain number of units");
        return zero_value();
    }
    if (uarg->kind != CALC_STR) {
        calc_fail(c, "date_add() unit must be a string");
        return zero_value();
    }
    double d = narg->num;
    if (!isfinite(d) || fabs(d - round(d)) > 1e-9) {
        calc_fail(c, "date_add() needs a whole number of units");
        return zero_value();
    }
    long long cnt = (long long)llround(d);
    const char *u = uarg->str;
    if (str_ieq(u, "day") || str_ieq(u, "days") ||
        str_ieq(u, "week") || str_ieq(u, "weeks")) {
        int weeks = str_ieq(u, "week") || str_ieq(u, "weeks");
        if (cnt > 600000 || cnt < -600000) {
            calc_fail(c, "date_add() offset is too large");
            return zero_value();
        }
        long long out = base + (weeks ? 7 : 1) * cnt;
        if (!date_in_range(out)) {
            calc_fail(c, "date is out of range (years 1-9999)");
            return zero_value();
        }
        return date_value(out);
    }
    if (str_ieq(u, "month") || str_ieq(u, "months") ||
        str_ieq(u, "year") || str_ieq(u, "years")) {
        int years = str_ieq(u, "year") || str_ieq(u, "years");
        if (cnt > 120000 || cnt < -120000) {
            calc_fail(c, "date_add() offset is too large");
            return zero_value();
        }
        long long months = years ? cnt * 12 : cnt;
        long long out = 0;
        if (add_calendar_months(base, months, &out) != 0 ||
            !date_in_range(out)) {
            calc_fail(c, "date is out of range (years 1-9999)");
            return zero_value();
        }
        return date_value(out);
    }
    calc_fail(c, "date_add() unit must be days, weeks, months or years");
    return zero_value();
}

static CalcValue fn_date_diff(CalcParser *c, CalcValue *args, int n) {
    if (n != 2 && n != 3) {
        calc_fail(c, "date_diff() expects 2 or 3 arguments, got %d", n);
        return zero_value();
    }
    long long from = 0, to = 0;
    if (value_as_date(c, &args[0], &from) != 0) return zero_value();
    if (value_as_date(c, &args[1], &to) != 0) return zero_value();
    double factor = 86400.0;
    const char *disp = "days";
    if (n == 3) {
        if (args[2].kind != CALC_STR) {
            calc_fail(c, "date_diff() unit must be a string");
            return zero_value();
        }
        const char *u = args[2].str;
        if (str_ieq(u, "day") || str_ieq(u, "days")) {
            factor = 86400.0; disp = "days";
        } else if (str_ieq(u, "week") || str_ieq(u, "weeks")) {
            factor = 604800.0; disp = "weeks";
        } else if (str_ieq(u, "hour") || str_ieq(u, "hours")) {
            factor = 3600.0; disp = "hours";
        } else if (str_ieq(u, "minute") || str_ieq(u, "minutes")) {
            factor = 60.0; disp = "minutes";
        } else if (str_ieq(u, "second") || str_ieq(u, "seconds")) {
            factor = 1.0; disp = "seconds";
        } else {
            calc_fail(c, "date_diff() unit must be days, weeks, hours, minutes or seconds");
            return zero_value();
        }
    }
    CalcValue r = zero_value();
    r.num = (double)(to - from) * 86400.0;
    r.dim[CD_T] = 1;
    r.has_unit = 1;
    r.unit.factor = factor;
    r.unit.offset = 0.0;
    memcpy(r.unit.dim, r.dim, sizeof r.dim);
    snprintf(r.unit.name, sizeof r.unit.name, "%s", disp);
    return r;
}

static CalcValue fn_weekday(CalcParser *c, CalcValue *args, int n) {
    if (n != 1) {
        calc_fail(c, "weekday() expects 1 argument, got %d", n);
        return zero_value();
    }
    long long days = 0;
    if (value_as_date(c, &args[0], &days) != 0) return zero_value();
    static const char *const names[7] = {
        "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday",
        "Saturday"
    };
    int idx = (int)(((days + 4) % 7 + 7) % 7);
    CalcValue r = zero_value();
    r.kind = CALC_STR;
    snprintf(r.str, sizeof r.str, "%s", names[idx]);
    return r;
}

static CalcValue calc_call(CalcParser *c, const char *name) {
    c->p++;   // '('
    CalcValue args[CALC_MAX_ARGS];
    int n = 0;
    calc_skip(c);
    if (*c->p != ')') {
        for (;;) {
            if (n >= CALC_MAX_ARGS) {
                calc_fail(c, "too many arguments to %s()", name);
                return zero_value();
            }
            args[n++] = calc_to(c);
            if (c->failed) return zero_value();
            calc_skip(c);
            if (*c->p == ',') {
                c->p++;
                continue;
            }
            break;
        }
    }
    if (*c->p != ')') {
        calc_fail(c, "expected ')' after %s() arguments", name);
        return zero_value();
    }
    c->p++;

    if (!strcmp(name, "date")) return fn_date(c, args, n);
    if (!strcmp(name, "date_add")) return fn_date_add(c, args, n);
    if (!strcmp(name, "date_diff")) return fn_date_diff(c, args, n);
    if (!strcmp(name, "weekday")) return fn_weekday(c, args, n);

    int need = 0;
    if (!strcmp(name, "sqrt") || !strcmp(name, "cbrt") ||
        !strcmp(name, "abs") || !strcmp(name, "fabs") ||
        !strcmp(name, "round") || !strcmp(name, "floor") ||
        !strcmp(name, "ceil") || !strcmp(name, "trunc") ||
        !strcmp(name, "ln") || !strcmp(name, "log") ||
        !strcmp(name, "log2") || !strcmp(name, "log10") ||
        !strcmp(name, "exp") || !strcmp(name, "sin") ||
        !strcmp(name, "cos") || !strcmp(name, "tan") ||
        !strcmp(name, "asin") || !strcmp(name, "acos") ||
        !strcmp(name, "atan") || !strcmp(name, "sinh") ||
        !strcmp(name, "cosh") || !strcmp(name, "tanh"))
        need = 1;
    else if (!strcmp(name, "pow") || !strcmp(name, "mod") ||
             !strcmp(name, "atan2") || !strcmp(name, "hypot") ||
             !strcmp(name, "min") || !strcmp(name, "max"))
        need = 2;
    else if (!strcmp(name, "clamp"))
        need = 3;
    else {
        calc_fail(c, "unknown function '%s'", name);
        return zero_value();
    }
    if (n != need) {
        calc_fail(c, "%s() expects %d argument%s, got %d",
                  name, need, need == 1 ? "" : "s", n);
        return zero_value();
    }
    double a[CALC_MAX_ARGS] = {0};
    int angle_ok = !strcmp(name, "sin") || !strcmp(name, "cos") ||
                   !strcmp(name, "tan");
    for (int i = 0; i < n; i++) {
        if (scalar_arg(c, &args[i], name, angle_ok && i == 0, &a[i]) != 0)
            return zero_value();
    }
    double r = 0;
    if (!strcmp(name, "sqrt")) r = sqrt(a[0]);
    else if (!strcmp(name, "cbrt")) r = cbrt(a[0]);
    else if (!strcmp(name, "abs") || !strcmp(name, "fabs")) r = fabs(a[0]);
    else if (!strcmp(name, "round")) r = round(a[0]);
    else if (!strcmp(name, "floor")) r = floor(a[0]);
    else if (!strcmp(name, "ceil")) r = ceil(a[0]);
    else if (!strcmp(name, "trunc")) r = trunc(a[0]);
    else if (!strcmp(name, "ln") || !strcmp(name, "log")) r = log(a[0]);
    else if (!strcmp(name, "log2")) r = log2(a[0]);
    else if (!strcmp(name, "log10")) r = log10(a[0]);
    else if (!strcmp(name, "exp")) r = exp(a[0]);
    else if (!strcmp(name, "sin")) r = sin(a[0]);
    else if (!strcmp(name, "cos")) r = cos(a[0]);
    else if (!strcmp(name, "tan")) r = tan(a[0]);
    else if (!strcmp(name, "asin")) r = asin(a[0]);
    else if (!strcmp(name, "acos")) r = acos(a[0]);
    else if (!strcmp(name, "atan")) r = atan(a[0]);
    else if (!strcmp(name, "sinh")) r = sinh(a[0]);
    else if (!strcmp(name, "cosh")) r = cosh(a[0]);
    else if (!strcmp(name, "tanh")) r = tanh(a[0]);
    else if (!strcmp(name, "pow")) r = pow(a[0], a[1]);
    else if (!strcmp(name, "mod")) r = fmod(a[0], a[1]);
    else if (!strcmp(name, "atan2")) r = atan2(a[0], a[1]);
    else if (!strcmp(name, "hypot")) r = hypot(a[0], a[1]);
    else if (!strcmp(name, "min")) r = a[0] < a[1] ? a[0] : a[1];
    else if (!strcmp(name, "max")) r = a[0] > a[1] ? a[0] : a[1];
    else if (!strcmp(name, "clamp"))
        r = a[0] < a[1] ? a[1] : (a[0] > a[2] ? a[2] : a[0]);
    if (!isfinite(r)) {
        calc_fail(c, "math domain error in %s()", name);
        return zero_value();
    }
    return make_scalar(r);
}

int calc_eval(const char *expr, char *out, size_t cap, char *err, size_t errcap) {
    if (out && cap) out[0] = 0;
    if (err && errcap) err[0] = 0;
    if (!expr) {
        if (err && errcap) snprintf(err, errcap, "empty expression");
        return -1;
    }
    size_t len = strlen(expr);
    if (len == 0) {
        if (err && errcap) snprintf(err, errcap, "empty expression");
        return -1;
    }
    if (len > CALC_MAX_EXPR) {
        if (err && errcap) snprintf(err, errcap, "expression is too long");
        return -1;
    }
    CalcParser c;
    memset(&c, 0, sizeof c);
    c.p = expr;
    if (load_currency_env(&c) != 0) {
        if (err && errcap) snprintf(err, errcap, "%s", c.err);
        return -1;
    }
    CalcValue v = calc_to(&c);
    if (!c.failed) {
        calc_skip(&c);
        if (*c.p) calc_fail(&c, "unexpected trailing input");
    }
    if (!c.failed && v.kind == CALC_NUM && !isfinite(v.num))
        calc_fail(&c, "result is not finite");
    if (c.failed) {
        if (err && errcap) snprintf(err, errcap, "%s", c.err);
        return -1;
    }
    if (!out || !cap) return 0;
    char buf[512];
    if (format_value(&c, &v, buf, sizeof buf) != 0) {
        if (err && errcap) snprintf(err, errcap, "result is too long");
        return -1;
    }
    if (snprintf(out, cap, "%s", buf) >= (int)cap) {
        if (err && errcap) snprintf(err, errcap, "result is too long");
        return -1;
    }
    return 0;
}
