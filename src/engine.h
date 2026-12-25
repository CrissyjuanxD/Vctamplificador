#pragma once
#include <windows.h>
#include <atomic>
#include <thread>

// Amplifica todo el audio del sistema sin drivers:
//  1. baja casi a cero el volumen de sesion de cada programa,
//  2. captura ese audio (process loopback, excluyendo este proceso),
//  3. lo amplifica, lo limita y lo reproduce en el dispositivo predeterminado.
// Con ganancia 1.0 no interviene: los programas suenan directamente.
class Engine {
public:
    enum class State { Idle, Starting, Active, NoDevice, Unsupported, Error };

    void start();
    void stop();  // Restaura los volumenes; bloquea hasta terminar.
    void setGain(float g) { gain_ = g; if (wake_) SetEvent(wake_); }
    void setBassCut(bool on) { bassCut_ = on; }
    State state() const { return state_; }
    long lastError() const { return hr_; }
    int tapMode() const { return tap_; }  // 0 sin medir, 1 antes del volumen, 2 despues
    int underruns() const { return underruns_; }  // huecos en la salida (diagnostico)
    int trims() const { return trims_; }          // recortes de cola para limitar el retraso
    float takePeak() { return peak_.exchange(0.0f); }

private:
    void controlLoop();
    std::atomic<float> gain_{1.0f}, peak_{0.0f};
    std::atomic<bool> bassCut_{true}, quit_{false};
    std::atomic<State> state_{State::Idle};
    std::atomic<long> hr_{0};
    std::atomic<int> tap_{0}, underruns_{0}, trims_{0};
    HANDLE wake_ = nullptr;
    std::thread thread_;
    friend struct Runner;
};
