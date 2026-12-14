// The navigation decoder registry (navdec.hpp)

#include "navdec.hpp"

#include <algorithm>
#include <complex>

namespace gnss {

namespace {
namespace navdec_impl {
NavFactory* factories() {
    static NavFactory t[NUM_SIG] = {};
    return t;
}
int* regs() {   // NavRegs per signal: two would leave the link order to pick one
    static int t[NUM_SIG] = {};
    return t;
}
bool selftest(std::string* why) {
    int n = 0;
    for (int i = 0; i < NUM_SIG; i++) {
        if (regs()[i] > 1) {
            *why = std::string(sig_def(static_cast<Sig>(i)).name) + ": two NavRegs (which one counts would be the link order's)";
            return false;
        }
        n += regs()[i];
    }
    *why = std::to_string(n) + " signals with a decoder";
    return true;
}
const SelftestReg st_navdec("navdec", selftest);

// the stand-in for a signal with short symbols and no decoder (make_symsync)
class SymSync : public NavDec {
public:
    SymSync(int key_, NavCtx* ctx_, int len, bool by_sec)
        : NavDec(key_, ctx_), len_(len), by_sec_(by_sec), ring_(static_cast<size_t>(len)), en_(static_cast<size_t>(len)),
          cnt_(static_cast<size_t>(len)) {}
    void epoch(int64_t k, cf prompt, bool ok, int64_t locked_ms) override {
        (void)ok;
        (void)locked_ms;
        if (by_sec_ || phase_ >= 0 || len_ <= 1) return;
        const size_t L = static_cast<size_t>(len_);
        if (k != next_) {   // (a gap: the window starts over)
            for (auto& v : ring_) v = 0;
            sum_ = 0;
            filled_ = 0;
        }
        next_ = k + 1;
        // the complex sum of the last len epochs (no phase lock needed): the window
        // that is a whole symbol sums the most energy - one across an edge cancels
        // part of it whenever the sign changes there
        const size_t r = static_cast<size_t>(k % len_);
        const std::complex<double> p(prompt.real(), prompt.imag());
        sum_ += p - ring_[r];
        ring_[r] = p;
        if (++filled_ >= len_) {
            const size_t ph = static_cast<size_t>((k + 1) % len_);   // a window ending at k began a symbol at this phase
            en_[ph] += std::norm(sum_);
            cnt_[ph]++;
        }
        if (++n_ % (50 * len_) != 0 || cnt_[0] < 50) return;
        // as LNAV's bit sync: a peak above its neighbours, 15 % over the mean, enough
        // sign changes to tell (not all symbols alike) - the same phase three times
        size_t b = 0;
        double mean = 0, lo = 1e300;
        std::vector<double> e(L);
        for (size_t i = 0; i < L; i++) {
            e[i] = cnt_[i] ? en_[i] / static_cast<double>(cnt_[i]) : 0;
            if (e[i] > e[b]) b = i;
            mean += e[i] / static_cast<double>(L);
            lo = std::min(lo, e[i]);
        }
        const bool peak = e[b] > e[(b + 1) % L] && e[b] > e[(b + L - 1) % L] && e[b] >= 1.15 * mean && lo <= 0.85 * e[b];
        if (!peak) hits_ = 0;
        else if (cand_ == static_cast<int>(b)) hits_++;
        else {
            cand_ = static_cast<int>(b);
            hits_ = 1;
        }
        if (hits_ >= 3) phase_ = cand_;
    }
    void gap(int64_t k) override {
        (void)k;
        next_ = -1;
    }
    bool time_at(int64_t k, double* t) const override {
        (void)k;
        (void)t;
        return false;
    }
    bool time_known() const override { return false; }
    // (short until the phase is known: the loops' sums one epoch)
    int sym_phase() const override { return phase_; }
    int sym_epochs() const override { return phase_ >= 0 ? len_ : 1; }
    // a secondary code that spans a data bit (B1I D1's NH: 20 ms): its start is the bit's
    void secondary_sync(int64_t k0, int period) override {
        if (!by_sec_) return;
        len_ = k0 >= 0 && period > 1 ? period : 1;
        phase_ = k0 >= 0 && period > 1 ? static_cast<int>(k0 % period) : -1;
    }
    const char* state() const override { return phase_ >= 0 ? "symbol sync" : "tracking"; }

private:
    int len_;
    bool by_sec_;
    int phase_ = -1;
    std::vector<std::complex<double>> ring_;
    std::complex<double> sum_ = 0;
    int64_t next_ = -1, filled_ = 0, n_ = 0;
    std::vector<double> en_;
    std::vector<int64_t> cnt_;
    int cand_ = -1, hits_ = 0;
};
}  // namespace navdec_impl
}  // namespace

std::unique_ptr<NavDec> make_symsync(Sig s, int key, int prn, NavCtx* ctx) {
    const SigDef& d = sig_def(s);
    const int len = std::max(1, d.sym_ms / d.period_ms);
    if (d.pilot || len >= 20) return nullptr;
    const bool by_sec = !secondary_code(s, prn, false).empty();
    auto p = std::make_unique<navdec_impl::SymSync>(key, ctx, len, by_sec);
    p->sig = s;
    p->prn = prn;
    return p;
}

NavReg::NavReg(Sig s, NavFactory f) {
    navdec_impl::regs()[sig_index(s)]++;
    navdec_impl::factories()[sig_index(s)] = f;
}

std::unique_ptr<NavDec> make_navdec(Sig s, int key, int prn, NavCtx* ctx) {
    const NavFactory f = navdec_impl::factories()[sig_index(s)];
    if (!f) return nullptr;
    std::unique_ptr<NavDec> d = f(key, ctx);
    if (d) {
        d->sig = s;
        d->prn = prn;
    }
    return d;
}

bool navdec_available(Sig s) { return navdec_impl::factories()[sig_index(s)] != nullptr; }

Eph* eph_last(NavCtx* ctx, int key, EphMsg m) {
    auto& last = ctx->state<EphByMsg>().last;
    auto it = last.find({key, m});
    return it == last.end() ? nullptr : &it->second;
}

void eph_store(NavCtx* ctx, const Eph& e) {
    ctx->state<EphByMsg>().last[{e.key, e.msg}] = e;
    ctx->eph[e.key] = e;
}

void eph_claim(NavCtx* ctx, int key, EphMsg m, const char* sig) {
    auto it = ctx->eph.find(key);
    if (it == ctx->eph.end() || it->second.msg == m) return;
    const Eph* own = eph_last(ctx, key, m);
    ctx->log.push_back(sat_name(key) + ": an ephemeris of its other message not used for " + sig +
                       (own ? " - this message's last one back" : " - none until this message gives one"));
    if (own) it->second = *own;
    else ctx->eph.erase(it);
}

}  // namespace gnss
