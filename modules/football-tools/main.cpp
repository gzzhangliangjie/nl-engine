// football-tools — FOOT M-F0：GPF 移植资产管线验收工具（A 类轨道，feat/football）。
// 只链 nl_core（nl/db PIMPL + nl/math）；零图形 API、零 GPU、无 kStage。
//
// Exit code contract (aligned with phys-tools / nanite-scene, showcase expectExit):
//   0 = PASS    1 = assertion / runtime failure    2 = usage error
//
// Subcommands:
//   selftest                    db roundtrip + anim-convert demo + 断言总闸
//   db-init <path.sqlite>       建 GPF 7 表 schema（regions/countries/leagues/teams/players/tournaments/tournamentdata）
//   db-check <path.sqlite>      验证 7 表存在且可查询
//   anim-convert <in.anim> <out.json>       GPF .anim 文本 -> AnimClip JSON
//   anim-convert --demo <out.anim> <out.json>  内嵌最小样本自产自验（ctest 无资产依赖）
//   anim-validate <clip.json>   验证 clip 结构 + GPF 必需骨骼集合齐全

#include "nl/db/db.hpp"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

int usage() {
    std::fprintf(stderr,
        "football-tools — GPF asset pipeline acceptance tool\n"
        "usage:\n"
        "  football-tools selftest\n"
        "  football-tools db-init <path.sqlite>\n"
        "  football-tools db-check <path.sqlite>\n"
        "  football-tools anim-convert <in.anim> <out.json>\n"
        "  football-tools anim-convert --demo <out.anim> <out.json>\n"
        "  football-tools anim-validate <clip.json>\n");
    return 2;
}

bool fail(const std::string& what) {
    std::fprintf(stderr, "football-tools: FAIL %s\n", what.c_str());
    return false;
}

// ---------------------------------------------------------------- db-init

// GPF 数据库 7 表（schema 出处：GPF mainmenu.cpp GoImportDB；字段按移植所需最小集）。
const char* kGpfSchema = R"SQL(
CREATE TABLE IF NOT EXISTS regions(id INTEGER PRIMARY KEY, name TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS countries(id INTEGER PRIMARY KEY, region_id INTEGER, name TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS leagues(id INTEGER PRIMARY KEY, country_id INTEGER, name TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS teams(id INTEGER PRIMARY KEY, league_id INTEGER, name TEXT NOT NULL,
    shortname TEXT, logo_url TEXT, kit_url TEXT, formation_xml TEXT, tactics_xml TEXT);
CREATE TABLE IF NOT EXISTS players(id INTEGER PRIMARY KEY, team_id INTEGER, name TEXT NOT NULL,
    role TEXT, shirt_number INTEGER, profile_xml TEXT);
CREATE TABLE IF NOT EXISTS tournaments(id INTEGER PRIMARY KEY, name TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS tournamentdata(tournament_id INTEGER, team_id INTEGER, season TEXT,
    played INTEGER, won INTEGER, drawn INTEGER, lost INTEGER, goalsfor INTEGER, goalsagainst INTEGER,
    points INTEGER);
)SQL";

int cmdDbInit(const std::string& path) {
    nl::db::Db db;
    if (!db.open(path)) return fail("open " + path + ": " + db.lastError()), 1;
    if (!db.exec(kGpfSchema)) return fail("exec schema: " + db.lastError()), 1;
    std::printf("football-tools: db-init OK %s\n", path.c_str());
    return 0;
}

int cmdDbCheck(const std::string& path) {
    static const char* kTables[] = {"regions", "countries", "leagues", "teams",
                                    "players", "tournaments", "tournamentdata"};
    nl::db::Db db;
    if (!db.open(path)) return fail("open: " + db.lastError()), 1;
    for (const char* t : kTables) {
        nl::db::QueryResult r;
        if (!db.query(std::string("SELECT count(*) FROM ") + t, r))
            return fail(std::string(t) + ": " + db.lastError()), 1;
        if (r.columnCount() != 1) return fail(std::string(t) + " query shape"), 1;
    }
    std::printf("football-tools: db-check OK (7 tables)\n");
    return 0;
}

// ---------------------------------------------------------------- anim-convert

// GPF .anim 文本解析（格式：逐行 "bone,frame,vals..."，30fps 四元数；player 行为根位移；
// <type> 块跳过）。出处见 nl-football/docs/GPF-FORMULAS.md §3；解析口径与 Godot 原型
// anim_loader.gd 一致（V 翻转在模型层，此处不做四元数坐标变换——那是运行时骨架层职责）。
struct AnimSample {
    double t = 0.0;
    // 骨骼行：四元数；player 行：位移(x,y,z)
    double a = 0.0, b = 0.0, c = 0.0, d = 0.0;
};

struct BoneTrackT {
    std::string bone;
    std::vector<double> times;
    std::vector<double> vals;  // 4 元组平铺（quat: x y z w；player: x y z）
    bool isRoot = false;       // player 行
};

bool parseAnimFile(const std::string& path, std::vector<BoneTrackT>& out, double& maxFrame) {
    std::ifstream f(path);
    if (!f) return false;
    std::string line;
    while (std::getline(f, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        // 去首尾空白
        size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        size_t e = line.find_last_not_of(" \t");
        std::string s = line.substr(b, e - b + 1);
        if (s.empty() || s[0] == '<' || s[0] == '#') continue;  // <type> 块 / 注释

        std::vector<std::string> parts;
        {
            std::stringstream ss(s);
            std::string tok;
            while (std::getline(ss, tok, ',')) parts.push_back(tok);
        }
        if (parts.size() < 6) continue;

        BoneTrackT t;
        t.bone = parts[0];
        t.isRoot = (t.bone == "player");
        const size_t stride = t.isRoot ? 4 : 5;  // frame + 3 位移 / frame + 4 四元数
        size_t i = 1;
        bool ok = true;
        while (i + stride - 1 < parts.size()) {
            double frame = std::strtod(parts[i].c_str(), nullptr);
            AnimSample smp;
            smp.t = frame / 30.0;
            smp.a = std::strtod(parts[i + 1].c_str(), nullptr);
            smp.b = std::strtod(parts[i + 2].c_str(), nullptr);
            smp.c = std::strtod(parts[i + 3].c_str(), nullptr);
            if (!t.isRoot) smp.d = std::strtod(parts[i + 4].c_str(), nullptr);
            t.times.push_back(smp.t);
            t.vals.push_back(smp.a);
            t.vals.push_back(smp.b);
            t.vals.push_back(smp.c);
            if (!t.isRoot) t.vals.push_back(smp.d);
            if (frame > maxFrame) maxFrame = frame;
            i += stride;
        }
        if (!ok || t.times.size() < 2) continue;
        out.push_back(std::move(t));
    }
    return !out.empty();
}

std::string jsonEscape(const std::string& s) {
    std::string o;
    for (char ch : s) {
        if (ch == '"' || ch == '\\') { o += '\\'; o += ch; }
        else if (ch == '\n') o += "\\n";
        else o += ch;
    }
    return o;
}

int cmdAnimConvert(const std::string& inPath, const std::string& outPath, bool demoFirst) {
    if (demoFirst) {
        // 内嵌最小样本：root 位移 0.5m 前进 + 全部 14 必需骨骼各两帧（ctest 无资产依赖）
        static const char* kBones[] = {"body", "middle", "neck",
            "left_shoulder", "left_elbow", "right_shoulder", "right_elbow",
            "left_thigh", "left_knee", "left_ankle", "right_thigh", "right_knee", "right_ankle"};
        std::ofstream f(inPath);
        if (!f) return fail("write demo anim"), 1;
        f << "player,0,0.0,0.0,0.0,4,0.0,0.5,0.0\n";
        f << "body,0,0,0,0,1,4,0,0,0,1\n";
        for (const char* b : kBones)
            f << b << ",0,0,0,0,1,4,0,0,0,1\n";
        f.close();
    }

    std::vector<BoneTrackT> tracks;
    double maxFrame = 0.0;
    if (!parseAnimFile(inPath, tracks, maxFrame)) return fail("parse " + inPath), 1;
    const double duration = maxFrame / 30.0;
    if (duration <= 0.0) return fail("non-positive duration"), 1;

    // 输出 AnimClip JSON（nl::anim::AnimClip 同构：duration + tracks[bone,times,quats/pos]）
    std::ofstream o(outPath);
    if (!o) return fail("write " + outPath), 1;
    o.precision(6);
    o << std::fixed;
    o << "{\n  \"duration\": " << duration << ",\n  \"tracks\": [\n";
    for (size_t ti = 0; ti < tracks.size(); ++ti) {
        const BoneTrackT& t = tracks[ti];
        o << "    {\"bone\": \"" << jsonEscape(t.bone) << "\", \"isRoot\": "
          << (t.isRoot ? "true" : "false") << ", \"times\": [";
        for (size_t k = 0; k < t.times.size(); ++k)
            o << t.times[k] << (k + 1 < t.times.size() ? ", " : "");
        o << "], \"values\": [";
        for (size_t k = 0; k < t.vals.size(); ++k)
            o << t.vals[k] << (k + 1 < t.vals.size() ? ", " : "");
        o << "]}";
        o << (ti + 1 < tracks.size() ? ",\n" : "\n");
    }
    o << "  ]\n}\n";
    o.close();

    std::printf("football-tools: anim-convert OK %s -> %s (bones=%zu duration=%.3fs)\n",
                inPath.c_str(), outPath.c_str(), tracks.size(), duration);
    return 0;
}

// GPF 骨架必需骨骼集（root player + 13 关节；缺任一 = clip 不完整）
const char* kRequiredBones[] = {"player", "body", "middle", "neck",
    "left_shoulder", "left_elbow", "right_shoulder", "right_elbow",
    "left_thigh", "left_knee", "left_ankle", "right_thigh", "right_knee", "right_ankle"};

int cmdAnimValidate(const std::string& clipPath) {
    std::ifstream f(clipPath);
    if (!f) return fail("open " + clipPath), 1;
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();

    if (text.find("\"duration\":") == std::string::npos)
        return fail("missing duration"), 1;
    for (const char* bone : kRequiredBones) {
        if (text.find("\"bone\": \"" + std::string(bone) + "\"") == std::string::npos)
            return fail(std::string("missing required bone: ") + bone), 1;
    }
    std::printf("football-tools: anim-validate OK %s (14 bones)\n", clipPath.c_str());
    return 0;
}

// ---------------------------------------------------------------- selftest

int cmdSelftest() {
    // 1) db roundtrip（:memory:）
    nl::db::Db db;
    if (!db.open(":memory:")) return fail(std::string("open memory: ") + db.lastError()), 1;
    if (!db.exec("CREATE TABLE t(id INTEGER PRIMARY KEY, name TEXT);"
                 "INSERT INTO t(name) VALUES('henry'), ('bergkamp');"))
        return fail("exec: " + db.lastError()), 1;
    nl::db::QueryResult r;
    if (!db.query("SELECT id, name FROM t ORDER BY id;", r))
        return fail("query: " + db.lastError()), 1;
    if (r.rowCount() != 2 || r.columns.size() != 2) return fail("db row/col shape"), 1;
    if (r.at(0, 1) != "henry" || r.at(1, 1) != "bergkamp") return fail("db cell values"), 1;
    // 错误路径：语法错误必须置 lastError 且返回 false
    if (db.query("SELEC nonsense", r) || db.lastError().empty())
        return fail("error path silent"), 1;

    // 2) anim-convert demo roundtrip（临时文件）
    const char* kDemoAnim = "football_selftest_demo.anim";
    const char* kDemoJson = "football_selftest_demo.json";
    if (cmdAnimConvert(kDemoAnim, kDemoJson, true) != 0) return 1;
    if (cmdAnimValidate(kDemoJson) != 0) return 1;
    std::remove(kDemoAnim);
    std::remove(kDemoJson);

    std::printf("football-tools selftest: PASS\n");
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    if (cmd == "selftest" && argc == 2) return cmdSelftest();
    if (cmd == "db-init" && argc == 3) return cmdDbInit(argv[2]);
    if (cmd == "db-check" && argc == 3) return cmdDbCheck(argv[2]);
    if (cmd == "anim-convert" && argc == 5 && std::string(argv[2]) == "--demo")
        return cmdAnimConvert(argv[3], argv[4], true);
    if (cmd == "anim-convert" && argc == 4) return cmdAnimConvert(argv[2], argv[3], false);
    if (cmd == "anim-validate" && argc == 3) return cmdAnimValidate(argv[2]);
    return usage();
}
