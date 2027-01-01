// Prueba de punta a punta en Windows real. Los reproductores deben ser procesos
// independientes (el motor excluye su propio arbol de procesos de la captura).
//   engine_test play <seg> <hz> <volumen de sesion, 0 = no tocar> <espera seg>
//   engine_test measure | crash | heal | volumes <esperado>
#include "../src/engine.h"
#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#define MUST(x) do { HRESULT h_ = (x); if (FAILED(h_)) { std::printf("FALLA %s = 0x%08lX\n", #x, (unsigned long)h_); std::fflush(stdout); std::exit(2); } } while (0)

static IMMDevice* device() {
    IMMDeviceEnumerator* en = nullptr;
    IMMDevice* d = nullptr;
    MUST(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**)&en));
    MUST(en->GetDefaultAudioEndpoint(eRender, eConsole, &d));
    return d;
}
static IAudioClient* openClient(DWORD flags, WAVEFORMATEX** f) {
    IAudioClient* c = nullptr;
    MUST(device()->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&c));
    MUST(c->GetMixFormat(f));
    MUST(c->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2000000, 0, *f, nullptr));
    return c;
}
static int play(double secs, double hz, float vol, double wait) {
    Sleep(DWORD(wait * 1000));
    WAVEFORMATEX* f;
    IAudioClient* c = openClient(0, &f);
    IAudioRenderClient* r;
    MUST(c->GetService(__uuidof(IAudioRenderClient), (void**)&r));
    ISimpleAudioVolume* v;
    MUST(c->GetService(__uuidof(ISimpleAudioVolume), (void**)&v));
    if (vol > 0) MUST(v->SetMasterVolume(vol, nullptr));
    UINT32 size, pad;
    c->GetBufferSize(&size);
    c->Start();
    double t = 0;
    const ULONGLONG end = GetTickCount64() + ULONGLONG(secs * 1000);
    while (GetTickCount64() < end) {
        MUST(c->GetCurrentPadding(&pad));
        const UINT32 n = size - pad;
        BYTE* d;
        if (n) {
            MUST(r->GetBuffer(n, &d));
            float* s = (float*)d;
            for (UINT32 i = 0; i < n; ++i, t += 1.0 / f->nSamplesPerSec)
                for (int ch = 0; ch < f->nChannels; ++ch) *s++ = float(0.05 * std::sin(6.283185307 * hz * t));
            r->ReleaseBuffer(n, 0);
        }
        Sleep(20);
    }
    return 0;
}
// Amplitud media de cada tono a la salida del dispositivo, en ventanas de 50 ms.
static void listen(double secs, double (&amp)[2], double* wobble = nullptr) {
    WAVEFORMATEX* f;
    IAudioClient* c = openClient(AUDCLNT_STREAMFLAGS_LOOPBACK, &f);
    IAudioCaptureClient* cap;
    MUST(c->GetService(__uuidof(IAudioCaptureClient), (void**)&cap));
    c->Start();
    std::vector<float> x;
    while (x.size() < size_t(secs * f->nSamplesPerSec)) {
        UINT32 n = 0;
        MUST(cap->GetNextPacketSize(&n));
        if (!n) { Sleep(5); continue; }
        BYTE* d; DWORD fl;
        MUST(cap->GetBuffer(&d, &n, &fl, nullptr, nullptr));
        if (fl & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) { std::printf("     la medicion perdio datos en %.2f s\n", double(x.size()) / f->nSamplesPerSec); }
        for (UINT32 i = 0; i < n; ++i) x.push_back(fl & AUDCLNT_BUFFERFLAGS_SILENT ? 0 : ((float*)d)[i * f->nChannels]);
        cap->ReleaseBuffer(n);
    }
    c->Stop();
    const size_t win = f->nSamplesPerSec / 20;
    double lo = 1e9, hi = 0;
    std::vector<double> all;
    for (int k = 0; k < 2; ++k) {
        double sum = 0; int count = 0;
        for (size_t at = 0; at + win <= x.size(); at += win, ++count) {
            double re = 0, im = 0;
            for (size_t i = 0; i < win; ++i) {
                const double p = 6.283185307 * (k ? 2000 : 1000) * double(i) / f->nSamplesPerSec;
                re += x[at + i] * std::cos(p); im += x[at + i] * std::sin(p);
            }
            const double a = 2 * std::sqrt(re * re + im * im) / double(win);
            sum += a;
            if (!k) { all.push_back(a); lo = std::fmin(lo, a); hi = std::fmax(hi, a); }
        }
        amp[k] = sum / count;
    }
    if (wobble) {
        // Porcentaje de ventanas de 50 ms que se apartan mas de 5 % de la mediana.
        std::vector<double> o = all;
        std::sort(o.begin(), o.end());
        const double mid = o[o.size() / 2];
        int off = 0;
        for (size_t i = 0; i < all.size(); ++i)
            if (std::fabs(all[i] - mid) > mid * 0.05) { ++off; std::printf("     irregular en %.2f s: %.5f\n", double(i) / 20, all[i]); }
        *wobble = 100.0 * off / double(all.size());
        std::printf("     mediana %.5f min %.5f max %.5f, ventanas irregulares %d de %d\n", mid, lo, hi, off, int(all.size()));
    }
    std::printf("     1 kHz %.5f   2 kHz %.5f\n", amp[0], amp[1]);
}
static int bad = 0;
static void near_(double got, double want, const char* what) {
    const bool ok = std::fabs(got - want) <= want * 0.12;
    std::printf("%s %s: %.3f (esperado %.3f)\n", ok ? "ok  " : "FALLA", what, got, want);
    std::fflush(stdout);
    bad += !ok;
}
static bool volumes(float want, bool infoOnly = false) {
    IAudioSessionManager2* m; IAudioSessionEnumerator* e; int n = 0, seen = 0; bool ok = true;
    MUST(device()->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&m));
    MUST(m->GetSessionEnumerator(&e));
    e->GetCount(&n);
    for (int i = 0; i < n; ++i) {
        IAudioSessionControl* c; ISimpleAudioVolume* v; AudioSessionState s; float x = -1;
        if (FAILED(e->GetSession(i, &c))) continue;
        c->GetState(&s);
        c->QueryInterface(__uuidof(ISimpleAudioVolume), (void**)&v);
        v->GetMasterVolume(&x);
        std::printf("     sesion %d estado %d volumen %.4f\n", i, int(s), x);
        if (s == AudioSessionStateActive) { ++seen; ok &= std::fabs(x - want) < 0.01f; }
    }
    if (infoOnly) return true;
    std::printf("%s volumen de programas activos = %.2f\n", ok && seen ? "ok  " : "FALLA", want);
    return ok && seen;
}
static void waitActive(Engine& e) {
    for (int i = 0; i < 100 && e.state() != Engine::State::Active; ++i) Sleep(100);
    std::printf("     estado %d, captura %d, hr 0x%08lX\n", int(e.state()), e.tapMode(), (unsigned long)e.lastError());
    if (e.state() != Engine::State::Active) { std::printf("FALLA el motor no arranco\n"); std::fflush(stdout); e.stop(); std::exit(3); }
    Sleep(700);
}
int main(int argc, char** argv) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const char* mode = argc > 1 ? argv[1] : "";
    if (!std::strcmp(mode, "play")) return play(atof(argv[2]), atof(argv[3]), float(atof(argv[4])), atof(argv[5]));
    if (!std::strcmp(mode, "volumes")) return volumes(float(atof(argv[2])), argc > 3) ? 0 : 1;
    Engine e;
    if (!std::strcmp(mode, "crash")) {
        e.setGain(4); e.start(); waitActive(e);
        std::printf("     simulando un cierre inesperado\n"); std::fflush(stdout);
        TerminateProcess(GetCurrentProcess(), 0);
    }
    if (!std::strcmp(mode, "heal")) {
        e.start(); Sleep(2500);
        const bool ok = volumes(1.0f);
        e.stop();
        return ok ? 0 : 1;
    }
    double base[2], a[2], w = 0;
    double w0 = 0;
    listen(4, base, &w0);
    e.setGain(4); e.start(); waitActive(e);
    int u = e.underruns(), t = e.trims();
    listen(8, a, &w);
    std::printf("     huecos %d, recortes %d en 8 s\n", e.underruns() - u, e.trims() - t);
    near_(a[0] / base[0], 4, "400% / 100%");
    // Los cortes propios de la maquina virtual se ven tambien sin amplificar.
    const bool steady = w <= w0 + 3;
    std::printf("%s nivel estable: irregular %.1f %% (sin amplificar %.1f %%)\n", steady ? "ok  " : "FALLA", w, w0);
    bad += !steady;
    e.setGain(10); Sleep(500);
    listen(1, a);
    near_(a[0] / base[0], 10, "1000% / 100%");
    Sleep(2000);  // entra el segundo programa, con volumen propio de 0.5
    double late[2];
    listen(1, late);
    near_(late[0] / base[0], 10, "1000% con dos programas");
    e.setGain(1); Sleep(1500);
    listen(1, a);
    near_(a[0] / base[0], 1, "de vuelta a 100%");
    near_(late[1] / a[1], e.tapMode() == 2 ? 10 : 20, "programa abierto despues");
    e.setGain(3); waitActive(e);
    e.stop(); Sleep(300);
    listen(1, a);
    near_(a[0] / base[0], 1, "al salir");
    return bad ? 1 : 0;
}
