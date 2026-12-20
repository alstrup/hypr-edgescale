#pragma once
// Turns a window's class, title and running program into a short two-line label, using labels.conf.

#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

namespace labels {

enum eAgentState { AGENT_NONE, AGENT_WORKING, AGENT_READY, AGENT_NEEDS_YOU, AGENT_FAILED };

struct SLabel {
    std::string top, sub, badge;
    eAgentState state = AGENT_NONE;
    bool        operator==(const SLabel&) const = default;
};

inline std::string trim(std::string s) {
    const auto A = s.find_first_not_of(" \t\r\n");
    return A == std::string::npos ? "" : s.substr(A, s.find_last_not_of(" \t\r\n") - A + 1);
}

// ---- what runs in a terminal

struct SProc {
    std::string name, dir;
    int         pid = 0;
};

inline std::string slurp(const std::string& path) {
    std::ifstream     f(path, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

struct SStat {
    int  tty = 0, foreground = 0;
    bool ok = false;
};

inline SStat procStat(int pid) {
    const auto S     = slurp("/proc/" + std::to_string(pid) + "/stat");
    const auto PAREN = S.rfind(')'); // the name may contain anything
    if (PAREN == std::string::npos)
        return {};
    std::istringstream in(S.substr(PAREN + 1));
    std::string        state;
    int                ppid, pgrp, session;
    SStat              r;
    r.ok = bool(in >> state >> ppid >> pgrp >> session >> r.tty >> r.foreground);
    return r;
}

// The foreground program of the terminal window owned by `pid`. Empty when it can't be told for
// sure, e.g. when one terminal process serves several shells.
inline SProc foreground(int pid) {
    std::istringstream kids(slurp("/proc/" + std::to_string(pid) + "/task/" + std::to_string(pid) + "/children"));
    int                tty = 0, fg = 0;
    for (int kid; kids >> kid;) {
        const auto ST = procStat(kid);
        if (!ST.ok || ST.tty == 0 || ST.foreground <= 0)
            continue;
        if (tty && tty != ST.tty)
            return {};
        tty = ST.tty;
        fg  = ST.foreground;
    }
    if (!fg)
        return {};

    std::vector<std::string> args;
    std::istringstream       cmd(slurp("/proc/" + std::to_string(fg) + "/cmdline"));
    for (std::string a; args.size() < 8 && std::getline(cmd, a, '\0');)
        args.push_back(a);
    if (args.empty())
        return {};

    const auto BASE = [](std::string s) {
        s = s.substr(s.rfind('/') + 1);
        return s.starts_with('-') ? s.substr(1) : s; // login shells
    };
    SProc r{.name = BASE(args[0]), .pid = fg};
    // name scripts after themselves rather than their interpreter
    static const std::regex INTERPRETER("(node|bun|deno|python[0-9.]*|ruby|perl)");
    if (std::regex_match(r.name, INTERPRETER)) {
        for (size_t i = 1; i < args.size(); ++i) {
            if (!args[i].empty() && args[i][0] != '-' && args[i] != "run") {
                r.name = BASE(args[i]);
                break;
            }
        }
    }

    std::error_code ec;
    const auto      CWD  = std::filesystem::read_symlink("/proc/" + std::to_string(fg) + "/cwd", ec).string();
    const char*     HOME = getenv("HOME");
    r.dir                = HOME && CWD == HOME ? "~" : BASE(CWD);
    return r;
}

// ---- what an AI agent is doing

// Directories whose changes may mean that an agent's state changed
inline std::vector<std::string> agentDirs() {
    const char* HOME = getenv("HOME");
    const auto  H    = std::string{HOME ? HOME : ""};
    return {H + "/.claude/sessions", H + "/.claude/agent-states", H + "/.gemini/antigravity-cli/agent-states"};
}

// Claude Code records busy/idle itself. Marker files named <id>.blocked, .failed, .idle and .prompted,
// kept by hooks, add the rest; <id> is the process for Claude and the conversation for agy.
inline eAgentState agentState(const SProc& p) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const char*     HOME = getenv("HOME");
    if (!HOME || !p.pid)
        return AGENT_NONE;

    if (p.name == "claude") {
        const auto  BASE    = std::string{HOME} + "/.claude/";
        const auto  PID     = std::to_string(p.pid);
        const auto  SESSION = slurp(BASE + "sessions/" + PID + ".json");
        if (SESSION.empty())
            return AGENT_NONE;
        const auto HAS = [&](const char* what) { return fs::exists(BASE + "agent-states/" + PID + what, ec); };
        if (HAS(".blocked"))
            return AGENT_NEEDS_YOU;
        if (HAS(".failed"))
            return AGENT_FAILED;
        static const std::regex STATUS(R"re("status"\s*:\s*"(\w+)")re");
        std::smatch             m;
        const auto              IS = std::regex_search(SESSION, m, STATUS) ? m[1].str() : "";
        return IS == "busy" ? AGENT_WORKING : IS == "idle" ? AGENT_READY : IS == "waiting" ? AGENT_NEEDS_YOU : AGENT_NONE;
    }

    if (p.name == "agy") {
        // the conversation it has open
        for (const auto& fd : fs::directory_iterator("/proc/" + std::to_string(p.pid) + "/fd", ec)) {
            const auto FILE = fs::read_symlink(fd.path(), ec);
            if (ec || FILE.extension() != ".db" || FILE.parent_path().filename() != "conversations")
                continue;
            const auto MARK = (FILE.parent_path().parent_path() / "agent-states" / FILE.stem()).string();
            const auto HAS  = [&](const char* what) { return fs::exists(MARK + what, ec); };
            return HAS(".blocked") ? AGENT_NEEDS_YOU :
                HAS(".failed")     ? AGENT_FAILED :
                HAS(".idle") || HAS(".canceled") ? AGENT_READY :
                HAS(".prompted")   ? AGENT_WORKING :
                                     AGENT_NONE;
        }
    }
    return AGENT_NONE;
}

// ---- rules

struct SRule {
    std::optional<std::regex> cls, proc, title;
    std::string               top, sub, badge;
};

class CRules {
  public:
    explicit CRules(std::string path) : m_path(std::move(path)) {}

    // Returns the problems found, if the file was (re)read
    std::vector<std::string> refresh() {
        std::error_code ec;
        const auto      TIME = std::filesystem::last_write_time(m_path, ec);
        if (ec || (m_time && *m_time == TIME))
            return {};
        m_time = TIME;
        m_rules.clear();
        m_strip.clear();

        std::vector<std::string> errors;
        std::ifstream            f(m_path);
        std::string              line;
        for (int nr = 1; std::getline(f, line); ++nr) {
            line = trim(line);
            if (line.empty() || line[0] == '#')
                continue;
            std::vector<std::string> p;
            for (size_t at = 0;;) {
                const auto END = line.find(";;", at);
                p.push_back(trim(line.substr(at, END == std::string::npos ? END : END - at)));
                if (END == std::string::npos)
                    break;
                at = END + 2;
            }
            try {
                if (p[0] == "strip" && p.size() == 2)
                    m_strip.push_back(regex(p[1]).value());
                else if (p.size() >= 4 && p.size() <= 6) {
                    p.resize(6);
                    m_rules.push_back({regex(p[0]), regex(p[1]), regex(p[2]), p[3], p[4], p[5]});
                } else
                    errors.push_back("line " + std::to_string(nr) + ": expected class ;; program ;; title ;; line 1 ;; line 2 ;; badge");
            } catch (const std::exception& e) { errors.push_back("line " + std::to_string(nr) + ": " + e.what()); }
        }
        return errors;
    }

    SLabel label(const std::string& cls, std::string title, int pid) const {
        title = clean(cut(title, 200));
        SLabel r;
        try {
            for (const auto& s : m_strip)
                title = trim(std::regex_replace(title, s, ""));

            // "(63) Chat" - the common way for web apps to show unread counts
            static const std::regex UNREAD(R"(^\((\d+\+?)\) +(.+)$)");
            if (std::smatch m; std::regex_match(title, m, UNREAD)) {
                r.badge                = m[1];
                const std::string REST = m[2];
                title                  = REST;
            }

            std::optional<SProc> proc; // only looked up when a rule asks for it
            const auto           PROC = [&]() -> const SProc& {
                if (!proc)
                    proc = foreground(pid);
                return *proc;
            };

            for (const auto& rule : m_rules) {
                std::smatch m;
                if (rule.cls && !std::regex_match(cls, *rule.cls))
                    continue;
                if (rule.title && !std::regex_match(title, m, *rule.title))
                    continue;
                if (rule.proc && !std::regex_match(PROC().name, *rule.proc))
                    continue;

                const auto FILL = [&](const std::string& t) {
                    std::string out;
                    for (size_t i = 0; i < t.size(); ++i) {
                        if (t[i] == '$' && i + 1 < t.size() && isdigit(t[i + 1]))
                            out += m[t[++i] - '0'].str();
                        else if (t.compare(i, 7, "{title}") == 0)
                            out += title, i += 6;
                        else if (t.compare(i, 5, "{app}") == 0)
                            out += app(cls), i += 4;
                        else if (t.compare(i, 9, "{program}") == 0)
                            out += PROC().name, i += 8;
                        else if (t.compare(i, 5, "{dir}") == 0)
                            out += PROC().dir, i += 4;
                        else
                            out += t[i];
                    }
                    return trim(out);
                };
                r.top = FILL(rule.top);
                r.sub = FILL(rule.sub);
                if (const auto B = FILL(rule.badge); !B.empty())
                    r.badge = B;
                break;
            }
            if (proc)
                r.state = agentState(*proc);
        } catch (const std::exception&) {} // a title too complex for std::regex: fall through
        if (r.top.empty())
            r.top = title.empty() ? app(cls) : title;
        if (r.sub == r.top)
            r.sub.clear();
        return r;
    }

  private:
    static std::optional<std::regex> regex(const std::string& s) {
        if (s.empty() || s == "*")
            return std::nullopt;
        return std::regex(s, std::regex::ECMAScript | std::regex::optimize);
    }

    // Bounds the work for std::regex, without splitting a character
    static std::string cut(const std::string& s, size_t max) {
        if (s.size() <= max)
            return s;
        while (max > 0 && ((unsigned char)s[max] & 0xC0) == 0x80)
            max--;
        return s.substr(0, max);
    }

    // com.github.PintaProject.Pinta -> Pinta
    static std::string app(const std::string& cls) {
        auto s = cls.find(' ') == std::string::npos ? cls.substr(cls.rfind('.') + 1) : cls;
        for (size_t i = 0; i < s.size(); ++i) {
            if (s[i] == '-' || s[i] == '_')
                s[i] = ' ';
            if (i == 0 || s[i - 1] == ' ')
                s[i] = toupper(s[i]);
        }
        return s;
    }

    // Drops the status signs and spinners that terminal programs put first (U+2500-U+28FF, * and ·)
    static std::string clean(std::string t) {
        for (auto& c : t) {
            if ((unsigned char)c < 0x20)
                c = ' ';
        }
        size_t i = 0;
        while (i < t.size()) {
            const auto C = [&](size_t n) { return i + n < t.size() ? (unsigned char)t[i + n] : 0; };
            if (C(0) == ' ')
                i++;
            else if (C(0) == '*' && C(1) == ' ')
                i += 2;
            else if (C(0) == 0xC2 && C(1) == 0xB7)
                i += 2;
            else if (C(0) == 0xE2 && C(1) >= 0x94 && C(1) <= 0xA3)
                i += 3;
            else
                break;
        }
        return trim(t.substr(i));
    }

    std::string                                    m_path;
    std::optional<std::filesystem::file_time_type> m_time;
    std::vector<SRule>                             m_rules;
    std::vector<std::regex>                        m_strip;
};

} // namespace labels
