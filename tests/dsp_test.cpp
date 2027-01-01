#include "../src/dsp.h"
#include <cstdio>
static int bad = 0;
static void check(bool ok, const char* what) { std::printf("%s %s\n", ok ? "ok  " : "FALLA", what); bad += !ok; }
static float run(float amp, float hz, float gain, bool cut, float* mx = nullptr) {
    Booster b; b.init(48000);
    std::vector<float> v(96000 * 2);
    for (int i = 0; i < 96000; ++i) v[i*2] = v[i*2+1] = amp * std::sin(6.2831853f * hz * i / 48000);
    for (size_t i = 0; i < 96000; i += 480) b.process(&v[i*2], 480, gain, cut);
    float p = 0, m = 0;
    for (size_t i = 0; i < v.size(); ++i) { m = std::max(m, std::fabs(v[i])); if (i > 96000) p = std::max(p, std::fabs(v[i])); }
    if (mx) *mx = m;
    return p;
}
int main() {
    check(std::fabs(run(0.05f, 1000, 10, true) - 0.5f) < 0.01f, "1000% multiplica por 10");
    check(std::fabs(run(0.0005f, 1000, 1000, true) - 0.5f) < 0.01f, "1000% compensando la atenuacion");
    float m; const float p = run(1.0f, 1000, 10, false, &m);
    check(m <= 0.9501f && p > 0.9f, "el limitador no pasa del techo");
    check(run(0.1f, 20, 4, true) < 0.05f, "filtra graves profundos");
    check(std::fabs(run(0.1f, 20, 4, false) - 0.4f) < 0.01f, "sin filtro conserva los graves");
    Limiter l; l.init(48000); unsigned s = 1; float mx = 0;
    for (int i = 0; i < 500000; ++i) { s = s * 1664525u + 1013904223u; float a = (int(s) / 2147483648.0f) * ((i / 700) % 5) * 3, c = -a; l.process(a, c); mx = std::max(mx, std::fabs(a)); }
    check(mx <= 0.95f, "ruido con saltos no satura");
    return bad;
}
