// ⬇ Update from the web page - see updater.hpp and docs/dev/update.md
// (design, safety, the build at the next start, tests).
#include "updater.hpp"

#include "networking/websocket_server.hpp"
#include "utils/json_escape.hpp"
#include "utils/process.hpp"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <unistd.h>
#endif

namespace updater {
namespace {

constexpr int QUICK_MS = 15000;          // a local git question (log, rev-list, diff on a Pi's SD card)
constexpr int FETCH_MS = 120000;         // git fetch over a slow link
constexpr int MERGE_MS = 180000;         // the fast-forward: rewrites the changed files on an SD card
constexpr long long REPEAT_MS = 3000;    // the same request this soon after the last one ended is refused
constexpr size_t MAX_COMMITS = 50;       // the new commits a page lists
constexpr size_t MAX_FILES = 20;         // locally changed / blocking files a page lists

struct Commit {
    std::string hash, full, date, subject;   // abbreviated + full hash, committer date (ISO 8601), subject
    long long count = -1;                    // commits on it (the r number); -1 = shallow clone / not known
};

// the checkout: the branch and what it follows
struct Repo {
    std::string root, branch, remote, merge_ref, upstream, upstream_short, url;
    bool shallow = false;
};

// what a look at the checkout found (worker thread, no lock)
struct Look {
    Commit local, remote;
    bool have_remote = false;
    long long ahead = 0, behind = 0;
    std::vector<Commit> commits;
    std::vector<std::string> modified, blocked;
    size_t modified_total = 0;
};

struct State {
    std::mutex mu;
    bool disabled = false;        // KRAKEN_NO_UPDATE
    bool restart_builds = false;  // KRAKEN_RESTART_BUILDS: run.sh builds a changed tree on a restart
    bool resolved = false;        // the startup look is done
    std::string why;              // not available: the reason code ("" = available)
    std::string why_detail;       // ... in words (the log, the page's tip)
    Repo repo;
    std::string start_head;       // the commit HEAD was on when this program started
    Look look;
    bool checked = false;         // a check (fetch) has succeeded since the start
    long long checked_ms = 0;     // when (steady clock)
    std::string busy;             // "" | "check" | "apply"
    long long last_ms = -1000000; // when the last request ended
    std::string last_op;          // ... and which it was (only a repeat is "too soon")
};
State& S() {
    static State s;
    return s;
}

long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool env_on(const char* name) {
    const char* v = std::getenv(name);
    return v && *v && std::string(v) != "0";
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) i++;
    return s.substr(i);
}

std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> v;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(sep, i);
        if (j == std::string::npos) j = s.size();
        v.push_back(s.substr(i, j - i));
        i = j + 1;
    }
    return v;
}

// a URL's user name / password / token never reaches a page or the log
// ("https://user:token@github.com/x" -> "https://github.com/x")
std::string strip_userinfo(std::string s) {
    size_t i = 0;
    while ((i = s.find("://", i)) != std::string::npos) {
        const size_t start = i + 3;
        size_t j = start;
        while (j < s.size() && s[j] != '/' && s[j] != '@' && s[j] != '\'' && s[j] != '"' &&
               !std::isspace(static_cast<unsigned char>(s[j])))
            j++;
        if (j < s.size() && s[j] == '@') s.erase(start, j + 1 - start);
        i = start;
    }
    return s;
}

#if defined(__linux__)
bool in_container() {
    const char* c = std::getenv("container");   // podman / systemd-nspawn
    return access("/.dockerenv", F_OK) == 0 || access("/run/.containerenv", F_OK) == 0 || (c && *c);
}
#endif

// ---- git ---------------------------------------------------------------------------------
// A question: its stdout (stderr discarded), true = it exited 0 in time.
// root "" = in the current directory.
bool git_out(const std::string& root, const std::vector<std::string>& args, std::string* out,
             int timeout_ms = QUICK_MS) {
    std::vector<std::string> a{"git"};
    if (!root.empty()) a.insert(a.end(), {"-C", root});
    a.insert(a.end(), args.begin(), args.end());
    out->clear();
    return kproc::run_capture(a, timeout_ms, out, nullptr, 1u << 20, true);
}
std::string git_line(const std::string& root, const std::vector<std::string>& args, bool* ok = nullptr) {
    std::string o;
    const bool r = git_out(root, args, &o);
    if (ok) *ok = r;
    return r ? trim(o) : std::string();
}

// git's output as one line for a page: no hints, no credentials, short
std::string git_message(const std::string& out) {
    std::string m;
    for (std::string l : split(out, '\n')) {
        l = trim(l);
        if (l.empty() || l.starts_with("hint:")) continue;
        for (const char* p : {"error: ", "fatal: "})
            if (l.starts_with(p)) l.erase(0, std::char_traits<char>::length(p));
        m += (m.empty() ? "" : "; ") + l;
        if (m.size() > 400) break;
    }
    m = strip_userinfo(m);
    for (char& c : m)
        if (static_cast<unsigned char>(c) < 0x20) c = ' ';
    return m.size() > 400 ? m.substr(0, 400) + "..." : m;
}

// A command that changes something (fetch, merge). It never asks for a
// password or a passphrase - it fails instead (nobody sees a prompt).
// "" = done, else the error.
std::string git_run(const std::string& root, const std::vector<std::string>& args, int timeout_ms) {
    kproc::SpawnOptions o;
    o.argv = {"git", "-C", root};
    o.argv.insert(o.argv.end(), args.begin(), args.end());
    o.search_path = true;
    o.in = kproc::Stdio::Null;
    o.out = kproc::Stdio::Pipe;
    o.err = kproc::Stdio::SameAsStdout;
    o.console = kproc::Console::None;
    o.kill_tree = true;   // fetch's children (git-remote-https, ssh) end with it at the timeout
    o.env_set = {{"GIT_TERMINAL_PROMPT", "0"}, {"GCM_INTERACTIVE", "never"}, {"GIT_MERGE_AUTOEDIT", "no"},
                 {"LC_ALL", "C"}};
    // ssh would ask on the terminal (the dashboard's) for a passphrase or a new host key
    if (!std::getenv("GIT_SSH_COMMAND") && git_line(root, {"config", "--get", "core.sshCommand"}).empty())
        o.env_set.emplace_back("GIT_SSH_COMMAND", "ssh -o BatchMode=yes");
    kproc::Process p;
    std::string err;
    if (!p.spawn(o, &err)) return "cannot run git: " + err;
    std::string out;
    char buf[2048];
    const long long t0 = now_ms();
    bool late = false;
    for (;;) {
        const ptrdiff_t n = p.read(kproc::Stream::Out, buf, sizeof buf, 500);
        if (n > 0) {
            if (out.size() < 16384) out.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0) break;
        if (now_ms() - t0 > timeout_ms) {
            late = true;
            break;
        }
    }
    kproc::ExitStatus st;
    if (late || !p.wait_for(5000, &st)) {
        p.kill();
        p.wait();
        return "git " + args[0] + ": no answer within " + std::to_string(timeout_ms / 1000) + " s";
    }
    if (st.ok()) return "";
    const std::string m = git_message(out);
    return m.empty() ? "git " + args[0] + " " + st.describe() : m;
}

// the suite's checkout, the branch and what it follows. false + the reason code and its words
bool resolve(Repo* r, std::string* why, std::string* detail) {
    *r = Repo{};
    if (kproc::find_in_path("git").empty()) {
        *why = "no_git";
        *detail = "git is not installed";
        return false;
    }
    bool ok = false;
    r->root = git_line("", {"rev-parse", "--show-toplevel"}, &ok);
    std::error_code ec;
    const std::filesystem::path top(r->root);
    if (!ok || r->root.empty() || !std::filesystem::is_directory(top / "heimdall_v2", ec) ||
        !std::filesystem::is_directory(top / "kraken_doa_v2", ec)) {
        *why = "not_checkout";
        *detail = "not running from a git checkout of the suite";
        return false;
    }
    r->branch = git_line(r->root, {"symbolic-ref", "--quiet", "--short", "HEAD"}, &ok);
    if (!ok || r->branch.empty()) {
        *why = "no_branch";
        *detail = "the checkout is on no branch (a detached HEAD)";
        return false;
    }
    r->remote = git_line(r->root, {"config", "--get", "branch." + r->branch + ".remote"});
    r->merge_ref = git_line(r->root, {"config", "--get", "branch." + r->branch + ".merge"});
    r->upstream = git_line(r->root, {"rev-parse", "--symbolic-full-name", r->branch + "@{upstream}"}, &ok);
    if (r->remote.empty() || r->merge_ref.empty() || !ok || r->upstream.empty()) {
        *why = "no_upstream";
        *detail = "the branch " + r->branch + " follows no remote branch";
        return false;
    }
    r->upstream_short = git_line(r->root, {"rev-parse", "--abbrev-ref", r->branch + "@{upstream}"});
    if (r->upstream_short.empty()) r->upstream_short = r->upstream;
    if (r->remote != ".") r->url = strip_userinfo(git_line(r->root, {"remote", "get-url", r->remote}));
    r->shallow = git_line(r->root, {"rev-parse", "--is-shallow-repository"}) == "true";
    return true;
}

bool commit_info(const Repo& r, const std::string& ref, Commit* c) {
    std::string o;
    if (!git_out(r.root, {"log", "-1", "--abbrev=7", "--format=%h%x1f%H%x1f%cI%x1f%s", ref, "--"}, &o)) return false;
    const std::vector<std::string> f = split(trim(o), '\x1f');
    if (f.size() < 3) return false;
    *c = Commit{};
    c->hash = f[0];
    c->full = f[1];
    c->date = f[2];
    if (f.size() > 3) c->subject = f[3];
    if (!r.shallow) {
        const std::string n = git_line(r.root, {"rev-list", "--count", ref});
        if (!n.empty() && n.find_first_not_of("0123456789") == std::string::npos) c->count = std::stoll(n);
    }
    return true;
}

// NUL-separated file names (diff -z)
std::vector<std::string> z_list(const std::string& o) {
    std::vector<std::string> v;
    for (const std::string& s : split(o, '\0'))
        if (!s.empty()) v.push_back(s);
    return v;
}

// the checkout against its upstream as it is now (no fetch)
Look look_at(const Repo& r) {
    Look k;
    commit_info(r, "HEAD", &k.local);
    k.have_remote = commit_info(r, r.upstream, &k.remote);
    std::string o;
    if (k.have_remote) {
        // "<ahead>\t<behind>": commits only here, commits only upstream
        if (git_out(r.root, {"rev-list", "--left-right", "--count", "HEAD..." + r.upstream}, &o)) {
            const std::vector<std::string> f = split(trim(o), '\t');
            if (f.size() == 2 && !f[0].empty() && !f[1].empty() && f[0].find_first_not_of("0123456789") == std::string::npos &&
                f[1].find_first_not_of("0123456789") == std::string::npos) {
                k.ahead = std::stoll(f[0]);
                k.behind = std::stoll(f[1]);
            }
        }
        if (k.behind > 0 &&
            git_out(r.root, {"log", "-n", std::to_string(MAX_COMMITS), "--abbrev=7", "--format=%h%x1f%H%x1f%cI%x1f%s%x1e",
                             "HEAD.." + r.upstream, "--"},
                    &o)) {
            for (const std::string& rec : split(o, '\x1e')) {
                const std::vector<std::string> f = split(trim(rec), '\x1f');
                if (f.size() < 3) continue;
                Commit c;
                c.hash = f[0];
                c.full = f[1];
                c.date = f[2];
                if (f.size() > 3) c.subject = f[3];
                k.commits.push_back(std::move(c));
            }
        }
    }
    // local changes to tracked files - git diff, not git status: it compares
    // through the clean filter and never writes the index (version.md)
    std::vector<std::string> mod;
    if (git_out(r.root, {"--no-optional-locks", "diff", "--no-ext-diff", "--name-only", "-z", "--ignore-submodules=all",
                         "HEAD", "--"},
                &o))
        mod = z_list(o);
    k.modified_total = mod.size();
    // what the update would overwrite: a changed file it changes too, an
    // untracked file where it adds one (git refuses both; said up front)
    if (k.behind > 0 &&
        git_out(r.root, {"diff", "--no-ext-diff", "--no-renames", "--name-status", "-z", "HEAD", k.remote.full, "--"},
                &o)) {
        const std::vector<std::string> f = z_list(o);
        std::error_code ec;
        for (size_t i = 0; i + 1 < f.size() && k.blocked.size() < MAX_FILES; i += 2) {
            const std::string& st = f[i];
            const std::string& path = f[i + 1];
            bool hit = false;
            for (const std::string& m : mod)
                if (m == path) hit = true;
            if (!hit && st == "A" && std::filesystem::exists(std::filesystem::path(r.root) / path, ec)) hit = true;
            if (hit) k.blocked.push_back(path);
        }
    }
    if (mod.size() > MAX_FILES) mod.resize(MAX_FILES);
    k.modified = std::move(mod);
    return k;
}

// ---- the state for the pages ---------------------------------------------------------------
std::string commit_json(const Commit& c) {
    return "{\"hash\":\"" + json_escape(c.hash) + "\",\"full\":\"" + json_escape(c.full) + "\",\"date\":\"" +
           json_escape(c.date) + "\",\"subject\":\"" + json_escape(c.subject) + "\",\"count\":" + std::to_string(c.count) +
           "}";
}
std::string list_json(const std::vector<std::string>& v) {
    std::string s = "[";
    for (size_t i = 0; i < v.size(); i++) s += (i ? ",\"" : "\"") + json_escape(v[i]) + "\"";
    return s + "]";
}

// {"update":{"available":..,"why":..,"busy":..,"restart_builds":..,"branch":..,"upstream":..,"url":..,
//            "shallow":..,"local":{commit},"running":<hash at the start>,"pending":..,"checked":..
//            [,"checked_ago_ms":..,"remote":{commit},"ahead":..,"behind":..,"commits":[..],"more":..]
//            ,"modified":[..],"modified_total":..,"blocked":[..][,"error":..,"for":..][,"note":..]}}
std::string message_locked(const State& s, const std::string& error = "", const std::string& for_op = "",
                           const std::string& note = "") {
    const bool avail = s.resolved && s.why.empty();
    std::string m = "{\"update\":{\"available\":" + std::string(avail ? "true" : "false") + ",\"why\":\"" +
                    (s.resolved ? s.why : "pending") + "\",\"why_detail\":\"" + json_escape(s.why_detail) +
                    "\",\"busy\":\"" + s.busy + "\",\"restart_builds\":" + (s.restart_builds ? "true" : "false");
    if (avail) {
        const Look& k = s.look;
        const std::string running = s.start_head.substr(0, 7);
        m += ",\"branch\":\"" + json_escape(s.repo.branch) + "\",\"upstream\":\"" + json_escape(s.repo.upstream_short) +
             "\",\"url\":\"" + json_escape(s.repo.url) + "\",\"shallow\":" + (s.repo.shallow ? "true" : "false") +
             ",\"local\":" + commit_json(k.local) + ",\"running\":\"" + json_escape(running) + "\",\"pending\":" +
             (!s.start_head.empty() && !k.local.full.empty() && k.local.full != s.start_head ? "true" : "false") +
             ",\"checked\":" + (s.checked ? "true" : "false");
        if (s.checked) {
            m += ",\"checked_ago_ms\":" + std::to_string(now_ms() - s.checked_ms) + ",\"ahead\":" + std::to_string(k.ahead) +
                 ",\"behind\":" + std::to_string(k.behind);
            if (k.have_remote) m += ",\"remote\":" + commit_json(k.remote);
            m += ",\"commits\":[";
            for (size_t i = 0; i < k.commits.size(); i++) m += (i ? "," : "") + commit_json(k.commits[i]);
            const long long more = k.behind - static_cast<long long>(k.commits.size());
            m += "],\"more\":" + std::to_string(more > 0 ? more : 0);
        }
        m += ",\"modified\":" + list_json(k.modified) + ",\"modified_total\":" + std::to_string(k.modified_total) +
             ",\"blocked\":" + list_json(k.blocked);
    }
    if (!error.empty()) m += ",\"error\":\"" + json_escape(error) + "\",\"for\":\"" + json_escape(for_op) + "\"";
    if (!note.empty()) m += ",\"note\":\"" + json_escape(note) + "\"";
    return m + "}}";
}

void broadcast_locked(const State& s, const std::string& error = "", const std::string& for_op = "",
                      const std::string& note = "") {
    WebSocketServer::broadcast_json_message(message_locked(s, error, for_op, note));
}

std::string version_words(const Commit& c) {
    return (c.count >= 0 ? "r" + std::to_string(c.count) + " · " : "") + c.hash;
}

// ---- the startup look and the requests (worker threads) ------------------------------------
void startup() {
    Repo r;
    std::string why, detail;
    const bool ok = resolve(&r, &why, &detail);
    Look k;
    if (ok) k = look_at(r);
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    s.resolved = true;
    if (ok) {
        s.repo = r;
        s.look = std::move(k);
        s.start_head = s.look.local.full;
        std::cout << "Updates from the page: " << r.branch << " <- " << r.upstream_short
                  << (r.url.empty() ? "" : " (" + r.url + ")") << ", running " << version_words(s.look.local)
                  << (s.restart_builds ? "; a restart builds a changed tree" : "") << std::endl;
    } else {
        s.why = why;
        s.why_detail = detail;
        std::cout << "Updates from the page: not available - " << detail << std::endl;
    }
    broadcast_locked(s);
}

void finish(const std::string& op, const Repo* r, Look* k, const std::string& err, const std::string& note) {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    if (r) {
        s.repo = *r;
        s.look = std::move(*k);
        if (op == "check" && err.empty()) {
            s.checked = true;
            s.checked_ms = now_ms();
        }
    }
    s.busy.clear();
    s.last_ms = now_ms();
    s.last_op = op;
    broadcast_locked(s, err, op, note);
}

void run(std::string op, std::string target, std::string branch_checked) {
    Repo r;
    std::string why, detail;
    if (!resolve(&r, &why, &detail)) {
        std::cerr << "Update: " << op << " failed: " << detail << std::endl;
        return finish(op, nullptr, nullptr, detail, "");
    }
    std::string err, note;
    if (op == "check") {
        std::cout << "Update: checking " << r.upstream_short << (r.url.empty() ? "" : " (" + r.url + ")") << std::endl;
        if (r.remote != ".") {
            // just this branch, into its remote-tracking ref (as a plain `git fetch` would)
            const std::string spec =
                r.upstream.starts_with("refs/remotes/") ? "+" + r.merge_ref + ":" + r.upstream : r.merge_ref;
            err = git_run(r.root, {"fetch", "--quiet", "--no-tags", "--no-recurse-submodules", "--", r.remote, spec},
                          FETCH_MS);
        }
    } else if (r.branch != branch_checked) {
        err = "the checkout is on another branch now (" + r.branch + ") - check for updates again";
    } else {
        // exactly the commit the page showed, and only as a fast-forward that
        // stays on the upstream: nothing local is ever merged, rebased or dropped
        std::string o;
        if (!git_out(r.root, {"rev-parse", "--verify", "--quiet", target + "^{commit}"}, &o))
            err = "the update is not here - check for updates again";
        else if (!git_out(r.root, {"merge-base", "--is-ancestor", target, r.upstream}, &o))
            err = "that commit is not on " + r.upstream_short + " - check for updates again";
        else if (!git_out(r.root, {"merge-base", "--is-ancestor", "HEAD", target}, &o))
            err = "this checkout has commits of its own that are not on " + r.upstream_short +
                  " - update it in a terminal (git pull)";
        else {
            Commit before;
            commit_info(r, "HEAD", &before);
            std::cout << "Update: fast-forwarding " << r.branch << " from " << before.hash << " to "
                      << target.substr(0, 7) << std::endl;
            err = git_run(r.root, {"merge", "--ff-only", "--no-stat", "--quiet", target}, MERGE_MS);
        }
    }
    Look k = look_at(r);
    if (err.empty() && op == "check") {
        std::cout << "Update: " << (k.behind ? std::to_string(k.behind) + " new commit" + (k.behind == 1 ? "" : "s")
                                             : std::string("up to date"))
                  << " on " << r.upstream_short << (k.ahead ? " (" + std::to_string(k.ahead) + " local)" : "")
                  << std::endl;
    } else if (err.empty()) {
        note = "Updated to " + version_words(k.local);
        std::cout << "Update: " << note << " - it is built at the next start" << std::endl;
    } else {
        std::cerr << "Update: " << op << " failed: " << err << std::endl;
    }
    finish(op, &r, &k, err, note);
}

}  // namespace

void init() {
    State& s = S();
    std::lock_guard<std::mutex> lk(s.mu);
    s.disabled = env_on("KRAKEN_NO_UPDATE");
    s.restart_builds = env_on("KRAKEN_RESTART_BUILDS");
    if (s.disabled) {
        s.resolved = true;
        s.why = "off";
        s.why_detail = "switched off (KRAKEN_NO_UPDATE)";
        std::cout << "Updates from the page: off (KRAKEN_NO_UPDATE)" << std::endl;
        return;
    }
#if defined(__linux__)
    if (in_container()) {
        s.resolved = true;
        s.why = "container";
        s.why_detail = "in a container: update the image";
        std::cout << "Updates from the page: not available in a container (update the image)" << std::endl;
        return;
    }
#endif
    std::thread(startup).detach();
}

std::string state_message() {
    std::lock_guard<std::mutex> lk(S().mu);
    return message_locked(S());
}

bool is_command(std::string_view m) { return m.starts_with("UPDATE:"); }

std::string handle_command(std::string_view m, bool from_page) {
    const std::string_view v = m.substr(7);
    std::string op, target;
    if (v == "check") op = "check";
    else if (v == "apply" || v.starts_with("apply:")) {
        op = "apply";
        if (v.size() > 6) target = std::string(v.substr(6));
    }
    // a refusal: every page gets the state again (the one that asked shows why)
    auto refuse = [&](const std::string& why) {
        std::cout << "Update: " << std::string(m.substr(0, 60)) << " refused (" << why << ")" << std::endl;
        if (from_page) {
            std::lock_guard<std::mutex> lk(S().mu);
            broadcast_locked(S(), "Refused: " + why, op);
        }
        return why;
    };
    // the AI assistant (ai_mcp.cpp refuses it as well), the settings replay,
    // the web mapper, the scanners: never
    if (!from_page) return refuse("only the page's own buttons may do this");
    if (op.empty()) return refuse("unknown request - check or apply");
    if (!target.empty() && (target.size() < 7 || target.size() > 64 ||
                            target.find_first_not_of("0123456789abcdef") != std::string::npos))
        return refuse("not a commit hash");
    State& s = S();
    std::string branch;
    {
        std::unique_lock<std::mutex> lk(s.mu);
        std::string why;
        if (!s.resolved) why = "still looking at the checkout";
        else if (!s.why.empty()) why = "not available: " + s.why_detail;
        else if (!s.busy.empty()) why = (s.busy == "check" ? "a check" : "an update") + std::string(" is in progress");
        else if (op == s.last_op && now_ms() - s.last_ms < REPEAT_MS) why = "too soon after the last " + op;
        else if (op == "apply" && !s.checked) why = "check for updates first";
        else if (op == "apply" && s.look.behind <= 0) why = "already up to date";
        if (!why.empty()) {
            lk.unlock();
            return refuse(why);
        }
        if (op == "apply" && target.empty()) target = s.look.remote.full;
        branch = s.repo.branch;
        s.busy = op;
        broadcast_locked(s);
    }
    std::cout << "Update: " << op << " requested from a web page" << std::endl;
    std::thread(run, op, target, branch).detach();
    return "";
}

}  // namespace updater
