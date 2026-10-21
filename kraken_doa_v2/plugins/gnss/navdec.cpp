// The navigation decoder registry (navdec.hpp)

#include "navdec.hpp"

namespace gnss {

namespace {
namespace navdec_impl {
NavFactory* factories() {
    static NavFactory t[NUM_SIG] = {};
    return t;
}
}  // namespace navdec_impl
}  // namespace

NavReg::NavReg(Sig s, NavFactory f) { navdec_impl::factories()[sig_index(s)] = f; }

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

}  // namespace gnss
