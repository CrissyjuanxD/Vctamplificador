#include "engine.h"
#include "dsp.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <mmdeviceapi.h>

#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

// ---- Definiciones de audioclientactivationparams.h (ausente en algunos SDK) ----
struct ProcessLoopbackParams { DWORD pid; int mode; };           // 0 incluir, 1 excluir arbol
struct ActivationParams { int type; ProcessLoopbackParams loop; };  // type 1 = process loopback
const wchar_t kLoopbackDevice[] = L"VAD\\Process_Loopback";

const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kMainSession = {0x5c1f3a52, 0x7d0e, 0x4b8c, {0x9a, 0x11, 0x2e, 0x6b, 0x8f, 0x40, 0xd7, 0x01}};
const GUID kProbeSession = {0x5c1f3a52, 0x7d0e, 0x4b8c, {0x9a, 0x11, 0x2e, 0x6b, 0x8f, 0x40, 0xd7, 0x02}};
const GUID kIAgileObject = {0x94ea2b94, 0xe9cc, 0x49e0, {0xc0, 0xff, 0xee, 0x64, 0xca, 0x8f, 0x5b, 0x90}};

// Factor al que se baja cada programa. La mezcla de Windows es en coma flotante:
// se puede deshacer despues sin perder calidad.
constexpr float kDuckPost = 0.01f;   // la captura ve el volumen: se conserva la proporcion
constexpr float kDuckPre = 0.001f;   // la captura no lo ve
constexpr float kDuckedMax = 0.0101f;
constexpr HRESULT kUnsupported = HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED);
const wchar_t kSessionsKey[] = L"Software\\VCTAmplificador\\Sessions";

template <class T> class Com {
public:
    Com() = default;
    Com(const Com& o) : p_(o.p_) { if (p_) p_->AddRef(); }
    Com(Com&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    Com& operator=(Com o) noexcept { std::swap(p_, o.p_); return *this; }
    ~Com() { reset(); }
    void reset() { if (p_) { p_->Release(); p_ = nullptr; } }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    T** put() { reset(); return &p_; }
    void** putVoid() { return reinterpret_cast<void**>(put()); }
private:
    T* p_ = nullptr;
};

struct Handle {
    HANDLE h;
    explicit Handle(bool manual = false) : h(CreateEventW(nullptr, manual, FALSE, nullptr)) {}
    ~Handle() { CloseHandle(h); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

#define TRY(expr) do { HRESULT hr__ = (expr); if (FAILED(hr__)) return hr__; } while (0)

template <class I> class Unknown : public I {
public:
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (!n) delete this;
        return n;
    }
protected:
    HRESULT query(REFIID iid, void** out, REFIID own) {
        if (iid == __uuidof(IUnknown) || iid == own) {
            *out = static_cast<I*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    virtual ~Unknown() = default;
private:
    std::atomic<ULONG> refs_{1};
};

class ActivateHandler : public Unknown<IActivateAudioInterfaceCompletionHandler> {
public:
    Handle done{true};
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        // Agil: Windows llama a este objeto desde otro hilo.
        return query(iid == kIAgileObject ? __uuidof(IUnknown) : iid, out,
                     __uuidof(IActivateAudioInterfaceCompletionHandler));
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(done.h);
        return S_OK;
    }
};

class SessionWatcher : public Unknown<IAudioSessionNotification> {
public:
    explicit SessionWatcher(HANDLE wake) : wake_(wake) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        return query(iid, out, __uuidof(IAudioSessionNotification));
    }
    HRESULT STDMETHODCALLTYPE OnSessionCreated(IAudioSessionControl*) override {
        SetEvent(wake_);
        return S_OK;
    }
private:
    HANDLE wake_;
};

class DeviceWatcher : public Unknown<IMMNotificationClient> {
public:
    DeviceWatcher(HANDLE wake, std::atomic<int>& gen) : wake_(wake), gen_(gen) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        return query(iid, out, __uuidof(IMMNotificationClient));
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return changed(); }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return changed(); }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        return flow == eRender && role == eConsole ? changed() : S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
private:
    HRESULT changed() { ++gen_; SetEvent(wake_); return S_OK; }
    HANDLE wake_;
    std::atomic<int>& gen_;
};

WAVEFORMATEXTENSIBLE stereoFloat(DWORD rate) {
    WAVEFORMATEXTENSIBLE f = {};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = 2;
    f.Format.nSamplesPerSec = rate;
    f.Format.wBitsPerSample = 32;
    f.Format.nBlockAlign = 8;
    f.Format.nAvgBytesPerSec = rate * 8;
    f.Format.cbSize = sizeof(f) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = 3;
    f.SubFormat = kFloat;
    return f;
}

struct Capture {
    Com<IAudioClient> client;
    Com<IAudioCaptureClient> service;
    Handle ready;

    HRESULT open(DWORD rate, bool excludeSelf) {
        using Fn = HRESULT(WINAPI*)(LPCWSTR, REFIID, PROPVARIANT*,
                                    IActivateAudioInterfaceCompletionHandler*,
                                    IActivateAudioInterfaceAsyncOperation**);
        HMODULE dll = LoadLibraryExW(L"mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        auto activate = dll ? reinterpret_cast<Fn>(reinterpret_cast<void*>(
            GetProcAddress(dll, "ActivateAudioInterfaceAsync"))) : nullptr;
        if (!activate) return kUnsupported;

        ActivationParams params = {1, {GetCurrentProcessId(), excludeSelf ? 1 : 0}};
        PROPVARIANT pv = {};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(params);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

        Com<ActivateHandler> handler;
        *handler.put() = new ActivateHandler;
        Com<IActivateAudioInterfaceAsyncOperation> op;
        HRESULT hr = activate(kLoopbackDevice, __uuidof(IAudioClient), &pv, handler.get(), op.put());
        // Windows anterior a la version 2004 no conoce este dispositivo virtual.
        if (FAILED(hr)) return kUnsupported;
        if (WaitForSingleObject(handler->done.h, 5000) != WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        HRESULT result = E_FAIL;
        Com<IUnknown> unk;
        TRY(op->GetActivateResult(&result, unk.put()));
        if (result == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) || result == E_INVALIDARG) return kUnsupported;
        TRY(result);
        TRY(unk->QueryInterface(__uuidof(IAudioClient), client.putVoid()));

        const auto fmt = stereoFloat(rate);
        TRY(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                               AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK,
                               2000000, 0, &fmt.Format, nullptr));
        TRY(client->SetEventHandle(ready.h));
        return client->GetService(__uuidof(IAudioCaptureClient), service.putVoid());
    }

    // Agrega a `out` todo lo pendiente.
    HRESULT read(std::vector<float>& out) {
        for (;;) {
            UINT32 packet = 0;
            TRY(service->GetNextPacketSize(&packet));
            if (!packet) return S_OK;
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            const HRESULT hr = service->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return S_OK;
            TRY(hr);
            const size_t at = out.size();
            out.resize(at + size_t(frames) * 2, 0.0f);
            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && data)
                std::memcpy(&out[at], data, size_t(frames) * 8);
            TRY(service->ReleaseBuffer(frames));
        }
    }
};

struct Render {
    Com<IAudioClient> client;
    Com<IAudioRenderClient> service;
    Handle ready;
    DWORD rate = 48000;
    UINT32 bufferFrames = 0, periodFrames = 480;

    HRESULT open(IMMDevice* dev, const GUID& session, float volume) {
        TRY(dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.putVoid()));
        WAVEFORMATEX* mix = nullptr;
        TRY(client->GetMixFormat(&mix));
        rate = mix->nSamplesPerSec;
        CoTaskMemFree(mix);
        const auto fmt = stereoFloat(rate);
        TRY(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                               AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                   AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                               400000, 0, &fmt.Format, &session));
        TRY(client->SetEventHandle(ready.h));
        TRY(client->GetBufferSize(&bufferFrames));
        REFERENCE_TIME period = 0;
        if (SUCCEEDED(client->GetDevicePeriod(&period, nullptr)) && period > 0)
            periodFrames = UINT32(period * rate / 10000000);
        Com<ISimpleAudioVolume> vol;
        TRY(client->GetService(__uuidof(ISimpleAudioVolume), vol.putVoid()));
        TRY(vol->SetMasterVolume(volume, nullptr));
        TRY(vol->SetMute(FALSE, nullptr));
        Com<IAudioSessionControl> ctl;
        if (SUCCEEDED(client->GetService(__uuidof(IAudioSessionControl), ctl.putVoid()))) {
            Com<IAudioSessionControl2> ctl2;
            if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), ctl2.putVoid())))
                ctl2->SetDuckingPreference(TRUE);
        }
        return client->GetService(__uuidof(IAudioRenderClient), service.putVoid());
    }
};

// Averigua si la captura ocurre antes (1) o despues (2) del volumen de sesion,
// con un tono propio a unos -80 dB, inaudible.
HRESULT probeTap(IMMDevice* dev, int& tap) {
    constexpr float amp = 0.01f, volume = 0.01f;
    Render out;
    TRY(out.open(dev, kProbeSession, volume));
    Capture in;
    TRY(in.open(out.rate, false));

    double phase = 0;
    const double step = 2 * 3.14159265358979 * 1000 / out.rate;
    auto fill = [&]() -> HRESULT {
        UINT32 pad = 0;
        TRY(out.client->GetCurrentPadding(&pad));
        const UINT32 n = out.bufferFrames - pad;
        if (!n) return S_OK;
        BYTE* data = nullptr;
        TRY(out.service->GetBuffer(n, &data));
        auto* f = reinterpret_cast<float*>(data);
        for (UINT32 i = 0; i < n; ++i, phase += step) f[i * 2] = f[i * 2 + 1] = float(amp * std::sin(phase));
        return out.service->ReleaseBuffer(n, 0);
    };
    TRY(fill());
    TRY(in.client->Start());
    TRY(out.client->Start());
    std::vector<float> got;
    const ULONGLONG end = GetTickCount64() + 500;
    HRESULT hr = S_OK;
    while (GetTickCount64() < end && SUCCEEDED(hr)) {
        WaitForSingleObject(out.ready.h, 20);
        hr = fill();
        if (SUCCEEDED(hr)) hr = in.read(got);
    }
    out.client->Stop();
    in.client->Stop();
    TRY(hr);

    // Amplitud del tono en los ultimos 200 ms.
    const size_t frames = got.size() / 2, want = out.rate / 5;
    if (frames < want) return HRESULT_FROM_WIN32(ERROR_NO_DATA);
    double re = 0, im = 0;
    for (size_t i = 0; i < want; ++i) {
        const double x = got[(frames - want + i) * 2];
        re += x * std::cos(step * double(i));
        im += x * std::sin(step * double(i));
    }
    const double ratio = 2 * std::sqrt(re * re + im * im) / double(want) / amp;
    if (ratio > 0.3 && ratio < 3) tap = 1;
    else if (ratio > volume * 0.3 && ratio < volume * 3) tap = 2;
    else return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);  // sin certeza no se amplifica
    return S_OK;
}

// ---- Volumenes originales guardados en el registro ----
// Windows recuerda el volumen de cada programa. Si uno se cierra (o esta app se
// interrumpe) mientras estaba atenuado, con esto se recupera al volver a verlo.
struct Store {
    static void save(const std::wstring& id, float v) {
        const DWORD d = DWORD(v * 1000000.0f + 0.5f);
        RegSetKeyValueW(HKEY_CURRENT_USER, kSessionsKey, id.c_str(), REG_DWORD, &d, sizeof(d));
    }
    static bool load(const std::wstring& id, float& v) {
        DWORD d = 0, size = sizeof(d);
        if (RegGetValueW(HKEY_CURRENT_USER, kSessionsKey, id.c_str(), RRF_RT_REG_DWORD, nullptr, &d, &size))
            return false;
        v = std::min(1.0f, float(d) / 1000000.0f);
        return true;
    }
    static void erase(const std::wstring& id) {
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kSessionsKey, id.c_str());
    }
};

class Sessions {
public:
    Sessions(IMMDeviceEnumerator* en, HANDLE wake) : enumerator_(en) {
        *watcher_.put() = new SessionWatcher(wake);
    }
    ~Sessions() { clearDevices(); }

    void refreshDevices() {
        clearDevices();
        Com<IMMDeviceCollection> all;
        UINT n = 0;
        if (FAILED(enumerator_->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, all.put()))) return;
        all->GetCount(&n);
        for (UINT i = 0; i < n; ++i) {
            Com<IMMDevice> dev;
            Com<IAudioSessionManager2> mgr;
            if (FAILED(all->Item(i, dev.put()))) continue;
            if (FAILED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, mgr.putVoid()))) continue;
            mgr->RegisterSessionNotification(watcher_.get());
            managers_.push_back(mgr);
        }
    }

    // tap 0: solo recupera programas que quedaron atenuados. 1 o 2: atenua todos.
    void scan(int tap) {
        for (auto& it : ducked_) it.second.seen = false;
        for (auto& mgr : managers_) {
            Com<IAudioSessionEnumerator> list;
            int n = 0;
            if (FAILED(mgr->GetSessionEnumerator(list.put()))) continue;
            list->GetCount(&n);
            for (int i = 0; i < n; ++i) visit(list.get(), i, tap);
        }
        // Programas cerrados: se intenta devolver su volumen, y el registro queda de respaldo.
        for (auto it = ducked_.begin(); it != ducked_.end();) {
            if (it->second.seen) { ++it; continue; }
            it->second.volume->SetMasterVolume(it->second.original, nullptr);
            it = ducked_.erase(it);
        }
    }

    void restoreAll() {
        for (auto& it : ducked_) {
            auto& s = it.second;
            AudioSessionState st = AudioSessionStateExpired;
            s.control->GetState(&st);
            if (SUCCEEDED(s.volume->SetMasterVolume(s.original, nullptr)) && st != AudioSessionStateExpired)
                Store::erase(s.id);
        }
        ducked_.clear();
    }

private:
    struct Entry {
        Com<IAudioSessionControl2> control;
        Com<ISimpleAudioVolume> volume;
        std::wstring id;
        float original = 1, applied = 1;
        bool seen = true;
    };

    static std::wstring take(LPWSTR s) {
        std::wstring r = s ? s : L"";
        CoTaskMemFree(s);
        return r;
    }

    static float duckedVolume(float original, int tap) {
        return tap == 2 ? original * kDuckPost : std::min(original, kDuckPre);
    }

    void visit(IAudioSessionEnumerator* list, int index, int tap) {
        Com<IAudioSessionControl> base;
        Entry e;
        if (FAILED(list->GetSession(index, base.put()))) return;
        if (FAILED(base->QueryInterface(__uuidof(IAudioSessionControl2), e.control.putVoid()))) return;
        if (FAILED(base->QueryInterface(__uuidof(ISimpleAudioVolume), e.volume.putVoid()))) return;
        DWORD pid = 0;
        e.control->GetProcessId(&pid);
        if (pid == GetCurrentProcessId()) return;
        AudioSessionState st;
        if (FAILED(e.control->GetState(&st)) || st == AudioSessionStateExpired) return;
        LPWSTR raw = nullptr;
        if (FAILED(e.control->GetSessionIdentifier(&raw))) return;
        e.id = take(raw);
        raw = nullptr;
        if (FAILED(e.control->GetSessionInstanceIdentifier(&raw))) return;
        const std::wstring key = take(raw);
        float now = 1;
        if (FAILED(e.volume->GetMasterVolume(&now))) return;

        auto it = ducked_.find(key);
        if (it != ducked_.end()) {
            Entry& old = it->second;
            old.seen = true;
            if (std::fabs(now - old.applied) < 0.0005f) return;
            // El usuario o el programa movio su volumen: ese es el nuevo original.
            // (Otra instancia del mismo programa pudo dejarlo ya atenuado.)
            if (now > kDuckedMax) old.original = now;
            old.applied = duckedVolume(old.original, tap);
            Store::save(old.id, old.original);
            old.volume->SetMasterVolume(old.applied, nullptr);
            return;
        }

        float saved = 0;
        const bool leftover = Store::load(e.id, saved) && now <= kDuckedMax && saved > now;
        e.original = leftover ? saved : now;
        if (!tap) {
            if (leftover && SUCCEEDED(e.volume->SetMasterVolume(saved, nullptr))) Store::erase(e.id);
            return;
        }
        e.applied = duckedVolume(e.original, tap);
        Store::save(e.id, e.original);
        if (SUCCEEDED(e.volume->SetMasterVolume(e.applied, nullptr))) ducked_[key] = e;
    }

    void clearDevices() {
        for (auto& m : managers_) m->UnregisterSessionNotification(watcher_.get());
        managers_.clear();
    }

    IMMDeviceEnumerator* enumerator_;
    Com<SessionWatcher> watcher_;
    std::vector<Com<IAudioSessionManager2>> managers_;
    std::map<std::wstring, Entry> ducked_;
};

}  // namespace

struct Runner {
    Engine& e;
    Handle stop{true};
    std::atomic<HRESULT> result{S_OK};
    std::atomic<bool> finished{false};
    Capture in;
    Render out;
    HANDLE rescan;  // despierta al hilo de control

    Runner(Engine& engine, HANDLE wake) : e(engine), rescan(wake) {}

    HRESULT open(IMMDevice* dev) {
        TRY(out.open(dev, kMainSession, 1.0f));
        return in.open(out.rate, true);
    }

    HRESULT loop() {
        Booster dsp;
        dsp.init(float(out.rate));
        std::vector<float> block, queue;
        size_t head = 0;  // primera muestra pendiente de `queue`
        const UINT32 target = std::min(out.bufferFrames, out.periodFrames * 2);
        const size_t maxQueue = size_t(out.rate / 12) * 2, keep = size_t(out.periodFrames) * 2;

        auto play = [&]() -> HRESULT {
            UINT32 pad = 0;
            TRY(out.client->GetCurrentPadding(&pad));
            if (pad >= target) return S_OK;
            const UINT32 n = target - pad;
            BYTE* data = nullptr;
            TRY(out.service->GetBuffer(n, &data));
            const size_t have = std::min(queue.size() - head, size_t(n) * 2);
            std::memset(data, 0, size_t(n) * 8);
            if (have < size_t(n) * 2) ++e.underruns_;
            if (have) std::memcpy(data, queue.data() + head, have * sizeof(float));
            head += have;
            if (head > 16384) { queue.erase(queue.begin(), queue.begin() + ptrdiff_t(head)); head = 0; }
            return out.service->ReleaseBuffer(n, 0);
        };

        TRY(play());
        TRY(in.client->Start());
        TRY(out.client->Start());
        const HANDLE events[] = {stop.h, in.ready.h, out.ready.h};
        for (;;) {
            const DWORD w = WaitForMultipleObjects(3, events, FALSE, 500);
            if (w == WAIT_OBJECT_0) return S_OK;
            block.clear();
            TRY(in.read(block));
            if (!block.empty()) {
                const bool post = e.tap_ == 2;
                float peak = 0;
                for (float x : block) peak = std::max(peak, std::fabs(x));
                if (post && peak > kDuckPost * 4) {
                    // Un programa nuevo aun no atenuado: ya se oye directo; amplificarlo
                    // daria un golpe de volumen.
                    std::fill(block.begin(), block.end(), 0.0f);
                    SetEvent(rescan);
                }
                const float gain = e.gain_ * (post ? 1.0f / kDuckPost : 1.0f);
                const float level = dsp.process(block.data(), block.size() / 2, gain, e.bassCut_);
                if (level > e.peak_) e.peak_ = level;
                queue.insert(queue.end(), block.begin(), block.end());
                if (queue.size() - head > maxQueue) { head = queue.size() - keep; ++e.trims_; }
            }
            TRY(play());
        }
    }

    void thread() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        result = loop();
        out.client->Stop();
        in.client->Stop();
        if (mm) AvRevertMmThreadCharacteristics(mm);
        CoUninitialize();
        finished = true;
        SetEvent(rescan);
    }
};

void Engine::start() {
    if (thread_.joinable()) return;
    quit_ = false;
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    thread_ = std::thread([this] { controlLoop(); });
}

void Engine::stop() {
    if (!thread_.joinable()) return;
    quit_ = true;
    SetEvent(wake_);
    thread_.join();
    CloseHandle(wake_);
    wake_ = nullptr;
    state_ = State::Idle;
}

void Engine::controlLoop() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        Com<IMMDeviceEnumerator> en;
        const HRESULT created = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                                 __uuidof(IMMDeviceEnumerator), en.putVoid());
        if (FAILED(created)) {
            hr_ = created;
            state_ = State::Error;
        } else {
            std::atomic<int> gen{0};
            Com<DeviceWatcher> devices;
            *devices.put() = new DeviceWatcher(wake_, gen);
            en->RegisterEndpointNotificationCallback(devices.get());
            {
                Sessions sessions(en.get(), wake_);
                sessions.refreshDevices();
                int seenGen = 0;
                auto wanted = [&] { return !quit_ && gain_ > 1.0f; };

                auto boost = [&]() -> HRESULT {
                    Com<IMMDevice> dev;
                    TRY(en->GetDefaultAudioEndpoint(eRender, eConsole, dev.put()));
                    if (!tap_) {
                        int tap = 0;
                        TRY(probeTap(dev.get(), tap));
                        tap_ = tap;
                    }
                    Runner run(*this, wake_);
                    TRY(run.open(dev.get()));
                    sessions.scan(tap_);
                    std::thread audio([&] { run.thread(); });
                    state_ = State::Active;
                    while (wanted() && !run.finished && gen == seenGen) {
                        WaitForSingleObject(wake_, 400);
                        sessions.scan(tap_);
                    }
                    SetEvent(run.stop.h);
                    audio.join();
                    return run.result;
                };

                while (!quit_) {
                    if (gen != seenGen) {
                        seenGen = gen;
                        sessions.refreshDevices();
                    }
                    if (!wanted()) {
                        state_ = State::Idle;
                        sessions.scan(0);
                        WaitForSingleObject(wake_, 1000);
                        continue;
                    }
                    if (state_ == State::Idle || state_ == State::Active) state_ = State::Starting;
                    const HRESULT hr = boost();
                    sessions.restoreAll();  // pase lo que pase, nadie queda en silencio
                    if (FAILED(hr) && !quit_) {
                        hr_ = hr;
                        state_ = hr == HRESULT_FROM_WIN32(ERROR_NOT_FOUND) ? State::NoDevice
                               : hr == kUnsupported ? State::Unsupported : State::Error;
                        const ULONGLONG until = GetTickCount64() + 1500;
                        for (ULONGLONG t; wanted() && gen == seenGen && (t = GetTickCount64()) < until;)
                            WaitForSingleObject(wake_, DWORD(until - t));
                    }
                }
                sessions.restoreAll();
            }
            en->UnregisterEndpointNotificationCallback(devices.get());
        }
    }
    CoUninitialize();
}
