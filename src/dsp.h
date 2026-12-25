// Procesamiento de audio: ganancia suavizada, filtro de graves y limitador.
// Sin dependencias de Windows para poder probarlo en cualquier sistema.
#pragma once
#include <algorithm>
#include <cmath>
#include <vector>

// Limitador estereo con anticipacion: la salida nunca supera `ceiling`.
class Limiter {
public:
    void init(float rate, float ceiling = 0.95f) {
        len_ = std::max(8, int(rate * 0.003f));
        ceil_ = ceiling;
        release_ = 1.0f - std::exp(-1.0f / (rate * 0.12f));
        delay_.assign(size_t(len_) * 2, 0.0f);
        env_.assign(len_, 1.0f);
        qVal_.assign(size_t(len_) + 1, 1.0f);
        qTime_.assign(size_t(len_) + 1, 0);
        head_ = count_ = pos_ = 0;
        time_ = 0;
        sum_ = len_;
        cur_ = 1.0f;
    }

    void process(float& l, float& r) {
        const float peak = std::max(std::fabs(l), std::fabs(r));
        const float need = peak > ceil_ ? ceil_ / peak : 1.0f;
        const int cap = len_ + 1;

        // Minimo de los ultimos len_ valores (cola monotona).
        while (count_ && qVal_[(head_ + count_ - 1) % cap] >= need) --count_;
        qVal_[(head_ + count_) % cap] = need;
        qTime_[(head_ + count_) % cap] = time_;
        ++count_;
        if (time_ - qTime_[head_] >= len_) { head_ = (head_ + 1) % cap; --count_; }
        const float low = qVal_[head_];
        ++time_;

        // Ataque inmediato y recuperacion lenta, promediados sobre la anticipacion.
        cur_ = low < cur_ ? low : cur_ + (low - cur_) * release_;
        sum_ += double(cur_) - env_[pos_];
        env_[pos_] = cur_;

        delay_[pos_ * 2] = l;
        delay_[pos_ * 2 + 1] = r;
        pos_ = (pos_ + 1) % len_;
        const float g = float(sum_ / len_);
        l = std::clamp(delay_[pos_ * 2] * g, -ceil_, ceil_);
        r = std::clamp(delay_[pos_ * 2 + 1] * g, -ceil_, ceil_);
    }

private:
    int len_ = 0, head_ = 0, count_ = 0, pos_ = 0;
    long long time_ = 0;
    float ceil_ = 1, release_ = 0, cur_ = 1;
    double sum_ = 0;
    std::vector<float> delay_, env_, qVal_;
    std::vector<long long> qTime_;
};

// Pasa-altos Butterworth de 2.o orden.
class HighPass {
public:
    void init(float rate, float hz) {
        const double w = 2 * 3.14159265358979 * hz / rate, c = std::cos(w);
        const double a = std::sin(w) / std::sqrt(2.0), a0 = 1 + a;
        b0_ = (1 + c) / 2 / a0; b1_ = -(1 + c) / a0;
        a1_ = -2 * c / a0; a2_ = (1 - a) / a0;
        z_[0][0] = z_[0][1] = z_[1][0] = z_[1][1] = 0;
    }
    float process(int ch, float x) {
        double* z = z_[ch];
        const double y = b0_ * x + z[0];
        z[0] = b1_ * x - a1_ * y + z[1];
        z[1] = b0_ * x - a2_ * y;
        return float(y);
    }

private:
    double b0_ = 1, b1_ = 0, a1_ = 0, a2_ = 0, z_[2][2] = {};
};

class Booster {
public:
    void init(float rate) {
        limiter_.init(rate);
        hp_.init(rate, 70.0f);
        smooth_ = 1.0f - std::exp(-1.0f / (rate * 0.02f));
        gain_ = 0; mix_ = 0;
    }
    // Procesa estereo intercalado y devuelve el pico de salida.
    float process(float* buf, size_t frames, float gain, bool bassCut) {
        float peak = 0;
        for (size_t i = 0; i < frames; ++i) {
            gain_ += (gain - gain_) * smooth_;
            mix_ += ((bassCut ? 1.0f : 0.0f) - mix_) * smooth_;
            float s[2];
            for (int c = 0; c < 2; ++c) {
                float x = buf[i * 2 + c];
                if (!std::isfinite(x)) x = 0;
                const float h = hp_.process(c, x);
                s[c] = (x + (h - x) * mix_) * gain_;
            }
            limiter_.process(s[0], s[1]);
            buf[i * 2] = s[0];
            buf[i * 2 + 1] = s[1];
            peak = std::max({peak, std::fabs(s[0]), std::fabs(s[1])});
        }
        return peak;
    }

private:
    Limiter limiter_;
    HighPass hp_;
    float gain_ = 0, mix_ = 0, smooth_ = 1;
};
