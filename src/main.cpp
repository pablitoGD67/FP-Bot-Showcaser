#include <Geode/Geode.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/PauseLayer.hpp>
#include <vector>
#include <map>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cctype>
#include <string>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <deque>

using namespace geode::prelude;

static constexpr int FPS_LIST[5] = {60, 90, 120, 240, 360};   // 90 = rango +60 -120
static constexpr int PRE = 14;    // pasos antes del click donde se guarda el checkpoint
static constexpr int MAXW = 10;   // ventana maxima que se mide (en pasos)

struct Click {
    int frame;      // paso de fisica desde el inicio del nivel
    bool down;
    int button;
    bool p1;
    int fp = 0;     // 0 = normal, si no: Hz/fps a los que es frame perfect
    int win = 0;    // ventana medida en pasos (0 = sin analizar)
};

struct BotState {
    enum Mode { Idle, Recording, Playing } mode = Idle;
    std::vector<Click> clicks;
    size_t next = 0;
    bool injecting = false;
    bool analyzing = false;
    bool stepping = false;
    bool frozen = false;  // frame stepper: el juego solo avanza con los botones
    int offset = 0;       // desfase del replay en pasos (lo calibra Analizar)
    int entry = 0;        // paso de fisica al ENTRAR a processCommands (referencia comun)
    bool inProcess = false;
    int base = 0;         // frame absoluto = paso del juego + base (se recalcula al reaparecer en un checkpoint)
    std::map<CheckpointObject*, int> cps;   // checkpoint -> frame absoluto en que se creo
    int dbg = 0;          // contador de lineas de diagnostico en el log
    std::string levelKey;
    int levelId = 0;
    std::string levelName;
    std::string recFile;  // archivo .fpr de la grabacion actual
};
static BotState g;

static CCLabelBMFont* g_fp = nullptr;
static CCLabelBMFont* g_status = nullptr;

static int getTps() { return (int)Mod::get()->getSettingValue<int64_t>("tps"); }

// ---- Ajustes (cache) ----
static bool s_trail = false, s_traj = false;
static int s_hbTps = 480;
static int s_manualOff = 0;
static float s_speed = 1.f;   // speedhack deseado
static bool s_inner = true, s_objs = false, s_stepper = false;
// Hitbox interior del jugador: proporcion FIJA medida de una captura del editor (93 px / 302 px = 0.30, o sea 9 de 30 unidades).
// Provisional hasta confirmarla. No es ajustable a proposito: es solo una referencia visual del valor real.
static constexpr float kInnerRatio = 0.30f;
static int s_every = 4;
static bool s_player = false;
static bool s_fpMarks = true;
static ccColor4F s_colMain = {1.f, 0.f, 0.f, 0.9f};
static ccColor4F s_colP1 = {1.f, 0.25f, 0.25f, 0.9f};
static ccColor4F s_colP2 = {0.3f, 0.5f, 1.f, 0.9f};
static ccColor4F s_colInner = {1.f, 1.f, 1.f, 0.9f};
static ccColor4F s_colHaz = {1.f, 0.f, 0.f, 0.8f};
static ccColor4F s_colSolid = {0.f, 0.5f, 1.f, 0.65f};
static CCMenu* g_stepMenu = nullptr;
static ccColor4F toF(ccColor4B c) { return ccc4f(c.r / 255.f, c.g / 255.f, c.b / 255.f, c.a / 255.f); }
static float s_trailSec = 1.f;
static void loadSettings() {
    s_trail = Mod::get()->getSettingValue<bool>("hitbox-trail");
    s_traj = Mod::get()->getSettingValue<bool>("show-trajectory");
    s_hbTps = (int)Mod::get()->getSettingValue<int64_t>("hitbox-tps");
    s_manualOff = (int)Mod::get()->getSettingValue<int64_t>("replay-offset");
    s_speed = std::max(0.05f, (float)Mod::get()->getSettingValue<double>("speedhack"));
    s_inner = Mod::get()->getSettingValue<bool>("hb-inner");
    s_objs = Mod::get()->getSettingValue<bool>("hb-objects");
    s_stepper = Mod::get()->getSettingValue<bool>("frame-stepper");
    s_player = Mod::get()->getSettingValue<bool>("hb-player");
    s_fpMarks = Mod::get()->getSettingValue<bool>("fp-markers");
    s_colMain = toF(Mod::get()->getSettingValue<ccColor4B>("color-main"));
    s_every = (int)Mod::get()->getSettingValue<int64_t>("hb-every");
    s_colP1 = toF(Mod::get()->getSettingValue<ccColor4B>("color-p1"));
    s_colP2 = toF(Mod::get()->getSettingValue<ccColor4B>("color-p2"));
    s_colInner = toF(Mod::get()->getSettingValue<ccColor4B>("color-inner"));
    s_colHaz = toF(Mod::get()->getSettingValue<ccColor4B>("color-hazard"));
    s_colSolid = toF(Mod::get()->getSettingValue<ccColor4B>("color-solid"));
    s_trailSec = (float)Mod::get()->getSettingValue<double>("hitbox-trail-seconds");
}

static int fpCat(int hz);
static ccColor4F fpCatColor(int cat);
static std::string fpCatShort(int cat);

// ---- Trayectoria (ruta precalculada con "Analizar") ----
static std::vector<CCPoint> g_path;
static CCDrawNode* g_trajNode = nullptr;

static void loadPath() {
    g_path.clear();
    if (g.levelKey.empty()) return;
    auto str = Mod::get()->getSavedValue<std::string>("path-" + g.levelKey, "");
    size_t pos = 0;
    while (pos < str.size()) {
        auto e = str.find(';', pos);
        if (e == std::string::npos) break;
        float x, y;
        if (std::sscanf(str.substr(pos, e - pos).c_str(), "%f,%f", &x, &y) == 2) g_path.push_back(CCPoint(x, y));
        pos = e + 1;
    }
}

static void savePath() {
    if (g.levelKey.empty()) return;
    std::string str;
    for (auto& pt : g_path) str += fmt::format("{:.1f},{:.1f};", pt.x, pt.y);
    Mod::get()->setSavedValue<std::string>("path-" + g.levelKey, str);
}

static void rebuildTrajectory(PlayLayer* pl) {
    if (g_trajNode && g_trajNode->getParent()) g_trajNode->removeFromParent();
    g_trajNode = nullptr;
    if (!pl || !s_traj || g_path.size() < 2 || !pl->m_objectLayer) return;
    auto n = CCDrawNode::create();
    for (size_t i = 1; i < g_path.size(); i++) {
        n->drawSegment(g_path[i - 1], g_path[i], 0.6f, ccc4f(0.2f, 1.f, 0.3f, 0.85f));
    }
    // un punto de color en cada click FP (queda guardado junto con el replay)
    if (s_fpMarks) {
        for (auto& c : g.clicks) {
            if (!c.down || !c.fp) continue;
            int idx = c.frame + g.offset - 1;
            if (idx < 0 || idx >= (int)g_path.size()) continue;
            n->drawDot(g_path[idx], 4.f, fpCatColor(fpCat(c.fp)));
        }
    }
    pl->m_objectLayer->addChild(n, 900);
    g_trajNode = n;
}

// el juego reinicia su reloj al reaparecer, asi que la velocidad se vuelve a aplicar cada frame
static void applySpeed() {
    if (!PlayLayer::get()) return;
    auto sch = CCDirector::get()->getScheduler();
    if (std::abs(sch->getTimeScale() - s_speed) > 0.0001f) sch->setTimeScale(s_speed);
}

$on_mod(Loaded) {
    loadSettings();
    listenForSettingChanges<bool>("hitbox-trail", [](bool v) { s_trail = v; });
    listenForSettingChanges<bool>("show-trajectory", [](bool v) {
        s_traj = v;
        if (auto pl = PlayLayer::get()) rebuildTrajectory(pl);
    });
    listenForSettingChanges<int64_t>("hitbox-tps", [](int64_t v) { s_hbTps = (int)v; });
    listenForSettingChanges<int64_t>("replay-offset", [](int64_t v) { s_manualOff = (int)v; });
    listenForSettingChanges<bool>("hb-inner", [](bool v) { s_inner = v; });
    listenForSettingChanges<bool>("hb-objects", [](bool v) { s_objs = v; });
    listenForSettingChanges<bool>("frame-stepper", [](bool v) {
        s_stepper = v;
        if (!v) g.frozen = false;
        if (g_stepMenu) g_stepMenu->setVisible(v);
    });
    listenForSettingChanges<bool>("hb-player", [](bool v) { s_player = v; });
    listenForSettingChanges<bool>("fp-markers", [](bool v) {
        s_fpMarks = v;
        if (auto pl = PlayLayer::get()) rebuildTrajectory(pl);
    });
    listenForSettingChanges<ccColor4B>("color-main", [](ccColor4B c) { s_colMain = toF(c); });
    listenForSettingChanges<int64_t>("hb-every", [](int64_t v) { s_every = (int)v; });
    listenForSettingChanges<ccColor4B>("color-p1", [](ccColor4B c) { s_colP1 = toF(c); });
    listenForSettingChanges<ccColor4B>("color-p2", [](ccColor4B c) { s_colP2 = toF(c); });
    listenForSettingChanges<ccColor4B>("color-inner", [](ccColor4B c) { s_colInner = toF(c); });
    listenForSettingChanges<ccColor4B>("color-hazard", [](ccColor4B c) { s_colHaz = toF(c); });
    listenForSettingChanges<ccColor4B>("color-solid", [](ccColor4B c) { s_colSolid = toF(c); });
    listenForSettingChanges<double>("hitbox-trail-seconds", [](double v) { s_trailSec = (float)v; });
    listenForSettingChanges<double>("speedhack", [](double v) { s_speed = std::max(0.05f, (float)v); });
}

// ---- Trail de hitboxes por paso de fisica (con pasos intermedios hasta hitbox-tps) ----
struct Trail {
    std::deque<CCDrawNode*> chunks;
    CCDrawNode* cur = nullptr;
    int inCur = 0;
    CCRect last1, last2;
    bool have1 = false, have2 = false;
    int lastFrame = -1;
    int n1 = 0, n2 = 0;
};
static Trail g_trail;

static void trailReset() {
    for (auto n : g_trail.chunks) if (n && n->getParent()) n->removeFromParent();
    g_trail = Trail();
}

static void drawRectOn(CCDrawNode* n, CCRect const& r, ccColor4F col) {
    CCPoint v[4] = {
        CCPoint(r.getMinX(), r.getMinY()), CCPoint(r.getMaxX(), r.getMinY()),
        CCPoint(r.getMaxX(), r.getMaxY()), CCPoint(r.getMinX(), r.getMaxY())
    };
    n->drawPolygon(v, 4, ccc4f(0.f, 0.f, 0.f, 0.f), 0.4f, col);
}

static CCRect lerpRect(CCRect const& a, CCRect const& b, float t) {
    return CCRect(
        a.origin.x + (b.origin.x - a.origin.x) * t,
        a.origin.y + (b.origin.y - a.origin.y) * t,
        a.size.width + (b.size.width - a.size.width) * t,
        a.size.height + (b.size.height - a.size.height) * t);
}

static CCRect shrinkRect(CCRect const& r, float k) {
    float w = r.size.width * k, h = r.size.height * k;
    return CCRect(r.getMidX() - w / 2, r.getMidY() - h / 2, w, h);
}

static void trailEmit(GJBaseGameLayer* gl, CCRect& last, bool& have, CCRect const& now, ccColor4F col) {
    int tps = getTps();
    int subs = std::max(1, (int)std::lround((double)s_hbTps / std::max(1, tps)));
    int every = std::max(1, s_every);
    int perChunk = 24;
    int maxChunks = (int)(s_trailSec * tps * subs / (every * perChunk)) + 2;
    int& cnt = (&last == &g_trail.last1) ? g_trail.n1 : g_trail.n2;
    int n = have ? subs : 1;
    for (int j = 1; j <= n; j++) {
        CCRect r = have ? lerpRect(last, now, (float)j / subs) : now;
        if (!g_trail.cur || g_trail.inCur >= perChunk) {
            auto node = CCDrawNode::create();
            gl->m_objectLayer->addChild(node, 1000);
            g_trail.chunks.push_back(node);
            g_trail.cur = node;
            g_trail.inCur = 0;
            while ((int)g_trail.chunks.size() > maxChunks) {
                g_trail.chunks.front()->removeFromParent();
                g_trail.chunks.pop_front();
            }
        }
        cnt++;
        if (!have || cnt % every == 0) {
            drawRectOn(g_trail.cur, r, col);
            if (s_inner) drawRectOn(g_trail.cur, shrinkRect(r, kInnerRatio), s_colInner);
            g_trail.inCur++;
        }
    }
    last = now;
    have = true;
}

static void trailCapture(GJBaseGameLayer* gl, bool isHalfTick) {
    if (!s_trail || isHalfTick || !PlayLayer::get()) return;
    if (!gl->m_objectLayer || !gl->m_player1) return;
    int frame = static_cast<int>(gl->m_gameState.m_currentProgress);
    if (frame == g_trail.lastFrame) return;
    g_trail.lastFrame = frame;
    trailEmit(gl, g_trail.last1, g_trail.have1, gl->m_player1->getObjectRect(), s_colP1);
    if (gl->m_player2 && gl->m_player2->isVisible()) {
        trailEmit(gl, g_trail.last2, g_trail.have2, gl->m_player2->getObjectRect(), s_colP2);
    }
}

// Ventana (en pasos) -> frecuencia FP, igual que la tabla del "Frame Window Counter"
static int hzClass(int N, int tps) {
    if (N < 1) N = 1;
    if (N > 10) return 0;
    int n = N;
    if (n >= 5 && (n & 1)) n++;   // 5-6 -> 40Hz, 7-8 -> 30Hz, 9-10 -> 24Hz
    return (int)std::lround(tps / (double)n);
}

// Categoria segun el fps minimo que exige el click (los rangos evitan "FP impostores")
static int fpCat(int hz) {
    if (hz <= 60) return 0;     // 60 fps (o menos)
    if (hz < 120) return 1;     // +60 -120
    if (hz == 120) return 2;
    if (hz < 240) return 3;     // +120 -240
    if (hz == 240) return 4;
    if (hz < 360) return 5;     // +240 -360
    return 6;                   // 360 o mas
}
static std::string fpCatText(int cat) {
    switch (cat) {
        case 0: return "a 60 fps";
        case 1: return "+60 fps -120 fps";
        case 2: return "a 120 fps";
        case 3: return "+120 fps -240 fps";
        case 4: return "a 240 fps";
        case 5: return "+240 fps -360 fps";
        default: return "a 360 fps";
    }
}
static ccColor4F fpCatColor(int cat) {
    switch (cat) {
        case 0: return ccc4f(0.45f, 1.f, 0.55f, 1.f);   // 60: verde claro
        case 1: return ccc4f(1.f, 0.95f, 0.3f, 1.f);    // +60 -120: amarillo
        case 2: return ccc4f(1.f, 0.6f, 0.2f, 1.f);     // 120: naranja
        case 3: return ccc4f(1.f, 0.4f, 0.4f, 1.f);     // +120 -240
        case 4: return ccc4f(1.f, 0.15f, 0.15f, 1.f);   // 240: rojo
        case 5: return ccc4f(1.f, 0.3f, 0.8f, 1.f);     // +240 -360
        default: return ccc4f(0.7f, 0.4f, 1.f, 1.f);    // 360: violeta
    }
}
static std::string fpCatShort(int cat) {
    switch (cat) {
        case 0: return "60";
        case 1: return "+60-120";
        case 2: return "120";
        case 3: return "+120-240";
        case 4: return "240";
        case 5: return "+240-360";
        default: return "360";
    }
}

// ---- Guardado en disco (una grabacion por nivel) ----
static std::string recKey(GJGameLevel* l) {
    return fmt::format("rec-{}-{}", (int)l->m_levelID, std::string(l->m_levelName));
}

// ---- Archivos de grabacion (.fpr): se escriben al instante y no se borran ----
static std::filesystem::path replaysDir() {
    auto d = Mod::get()->getSaveDir() / "replays";
    std::error_code ec;
    std::filesystem::create_directories(d, ec);
    return d;
}

static std::string sanitizeName(std::string n) {
    for (auto& ch : n) if (!std::isalnum((unsigned char)ch)) ch = '_';
    return n.empty() ? std::string("nivel") : n;
}

static void saveRec() {
    if (g.clicks.empty() || g.levelName.empty()) return;
    if (g.recFile.empty()) {
        char ts[32];
        std::time_t t = std::time(nullptr);
        std::strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", std::localtime(&t));
        g.recFile = (replaysDir() / fmt::format("{}_{}_{}.fpr", sanitizeName(g.levelName), g.levelId, ts)).string();
    }
    std::ofstream f(g.recFile, std::ios::trunc);
    if (!f) return;
    f << "FPR1\n" << "id=" << g.levelId << "\n" << "name=" << g.levelName << "\n"
      << "tps=" << getTps() << "\n" << "offset=" << g.offset << "\n" << "clicks\n";
    for (auto& c : g.clicks) {
        f << c.frame << ',' << (c.down ? 1 : 0) << ',' << c.button << ',' << (c.p1 ? 1 : 0)
          << ',' << c.fp << ',' << c.win << '\n';
    }
}

static void logRec(char const* why) {
    int downs = 0, last = 0;
    for (auto& c : g.clicks) { if (c.down) downs++; last = std::max(last, c.frame); }
    log::info("[FP Bot] {}: {} eventos, {} presiones, ultimo paso {}, archivo {}", why, g.clicks.size(), downs, last, g.recFile);
}

static bool readRecFile(std::filesystem::path const& path, int& id, std::string& name, int& offset, std::vector<Click>* out) {
    std::ifstream f(path);
    std::string line;
    if (!f || !std::getline(f, line) || line.rfind("FPR1", 0) != 0) return false;
    id = 0; name.clear(); offset = 0;
    while (std::getline(f, line)) {
        if (line == "clicks") break;
        if (line.rfind("id=", 0) == 0) id = std::atoi(line.c_str() + 3);
        else if (line.rfind("name=", 0) == 0) name = line.substr(5);
        else if (line.rfind("offset=", 0) == 0) offset = std::atoi(line.c_str() + 7);
    }
    if (out) {
        while (std::getline(f, line)) {
            int a, b, c, d, e, w = 0;
            if (std::sscanf(line.c_str(), "%d,%d,%d,%d,%d,%d", &a, &b, &c, &d, &e, &w) >= 5) {
                out->push_back(Click{a, b != 0, c, d != 0, e, w});
            }
        }
    }
    return true;
}

// carga la grabacion mas reciente de este nivel
static void loadRec() {
    g.clicks.clear();
    g.offset = 0;
    g.recFile.clear();
    if (g.levelName.empty()) return;
    std::filesystem::path best;
    std::filesystem::file_time_type bestT{};
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(replaysDir(), ec)) {
        if (e.path().extension() != ".fpr") continue;
        int id, off;
        std::string name;
        if (!readRecFile(e.path(), id, name, off, nullptr)) continue;
        if (id != g.levelId || name != g.levelName) continue;
        std::error_code e2;
        auto t = std::filesystem::last_write_time(e.path(), e2);
        if (best.empty() || t > bestT) { best = e.path(); bestT = t; }
    }
    if (!best.empty()) {
        int id, off;
        std::string name;
        std::vector<Click> v;
        if (readRecFile(best, id, name, off, &v) && !v.empty()) {
            g.clicks = v;
            g.offset = off;
            g.recFile = best.string();
            logRec("cargada");
            return;
        }
    }
    // migracion: grabaciones de versiones anteriores (guardadas dentro del mod)
    auto old = Mod::get()->getSavedValue<std::string>(g.levelKey, "");
    size_t pos = 0;
    while (pos < old.size()) {
        auto end = old.find(';', pos);
        if (end == std::string::npos) break;
        auto item = old.substr(pos, end - pos);
        pos = end + 1;
        int a, b, c, d, e, w = 0;
        if (std::sscanf(item.c_str(), "%d,%d,%d,%d,%d,%d", &a, &b, &c, &d, &e, &w) >= 5) {
            g.clicks.push_back(Click{a, b != 0, c, d != 0, e, w});
        }
    }
    if (!g.clicks.empty()) {
        g.offset = (int)Mod::get()->getSavedValue<int64_t>("calib-" + g.levelKey, 0);
        saveRec();
    }
}

// ---- Lector de replays .gdr2 (Eclipse / formato GDR2) ----
struct Gdr2 {
    bool ok = false;
    int tps = 0;
    std::string level;
    std::vector<Click> clicks;
};

static bool rdVar(std::vector<uint8_t> const& d, size_t& p, uint64_t& out) {
    out = 0;
    int shift = 0;
    while (p < d.size() && shift < 63) {
        uint8_t b = d[p++];
        out |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) return true;
        shift += 7;
    }
    return false;
}

static Gdr2 parseGdr2(std::filesystem::path const& path) {
    Gdr2 r;
    std::ifstream f(path, std::ios::binary);
    if (!f) return r;
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (d.size() < 8 || d[0] != 'G' || d[1] != 'D' || d[2] != 'R') return r;

    // Los inputs son un vector de varints [n, v1..vn] que termina justo al final del archivo.
    // Cada valor = (pasos desde el input anterior << 1) | down
    size_t bestQ = 0;
    uint64_t bestN = 0;
    for (size_t q = 3; q + 1 < d.size(); q++) {
        size_t p = q;
        uint64_t n;
        if (!rdVar(d, p, n) || n == 0 || n > 1000000) continue;
        bool good = true;
        for (uint64_t i = 0; i < n; i++) {
            uint64_t v;
            if (!rdVar(d, p, v)) { good = false; break; }
        }
        if (good && p == d.size() && n > bestN) { bestN = n; bestQ = q; }
    }
    if (!bestN) return r;

    size_t p = bestQ;
    uint64_t n;
    rdVar(d, p, n);
    int frame = 0;
    bool held = false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t v;
        rdVar(d, p, v);
        frame += (int)(v >> 1);
        bool down = (v & 1) != 0;
        if (down) { r.clicks.push_back({frame, true, 1, true, 0, 0}); held = true; }
        else if (held) { r.clicks.push_back({frame, false, 1, true, 0, 0}); held = false; }
    }

    // TPS: doble big-endian entero entre 30 y 1000 en la cabecera
    for (size_t i = 3; i + 8 <= bestQ; i++) {
        uint64_t bits = 0;
        for (int k = 0; k < 8; k++) bits = (bits << 8) | d[i + k];
        double v;
        std::memcpy(&v, &bits, 8);
        if (std::isfinite(v) && v >= 30 && v <= 1000 && v == std::floor(v)) { r.tps = (int)v; break; }
    }

    // nombre del nivel: ultima cadena imprimible justo antes de los inputs
    for (size_t s0 = 3; s0 < bestQ; s0++) {
        size_t pp = s0;
        uint64_t len;
        if (!rdVar(d, pp, len) || len < 1 || len > 80 || pp + len > bestQ) continue;
        size_t end = pp + len;
        if (bestQ - end > 8) continue;
        bool printable = true;
        for (size_t k = pp; k < end; k++) if (d[k] < 0x20 || d[k] > 0x7e) { printable = false; break; }
        if (printable && len > r.level.size()) r.level.assign((char const*)&d[pp], len);
    }
    r.ok = !r.clicks.empty();
    return r;
}

static std::vector<std::filesystem::path> findReplays() {
    std::vector<std::filesystem::path> out;
    std::vector<std::filesystem::path> roots = {Mod::get()->getSaveDir(), dirs::getGeodeDir()};
    for (auto& root : roots) {
        std::error_code ec;
        if (!std::filesystem::exists(root, ec)) continue;
        std::filesystem::recursive_directory_iterator it(
            root, std::filesystem::directory_options::skip_permission_denied, ec);
        std::filesystem::recursive_directory_iterator endIt;
        for (; !ec && it != endIt; it.increment(ec)) {
            std::error_code e2;
            if (it->is_regular_file(e2) && it->path().extension() == ".gdr2") {
                if (std::find(out.begin(), out.end(), it->path()) == out.end()) out.push_back(it->path());
            }
        }
    }
    return out;
}

// importa el .gdr2 mas reciente (prefiere el del mismo nivel)
static bool importReplay(std::string const& levelName, std::string& msg) {
    auto files = findReplays();
    if (files.empty()) { msg = "No encontre ningun .gdr2 en la carpeta de Geode"; return false; }
    std::sort(files.begin(), files.end(), [](auto& a, auto& b) {
        std::error_code e1, e2;
        return std::filesystem::last_write_time(a, e1) > std::filesystem::last_write_time(b, e2);
    });
    Gdr2 best;
    std::filesystem::path bestPath;
    for (auto& f : files) {
        auto r = parseGdr2(f);
        if (!r.ok) continue;
        if (r.level == levelName) { best = r; bestPath = f; break; }
        if (!best.ok) { best = r; bestPath = f; }
    }
    if (!best.ok) { msg = "Ningun .gdr2 se pudo leer"; return false; }
    g.clicks = best.clicks;
    g.next = 0;
    g.offset = 0;
    Mod::get()->setSavedValue<int64_t>("calib-" + g.levelKey, 0);
    if (best.tps > 0) Mod::get()->setSettingValue<int64_t>("tps", best.tps);
    g.recFile.clear();   // el replay importado se guarda como archivo nuevo
    saveRec();
    int downs = 0;
    for (auto& c : g.clicks) if (c.down) downs++;
    msg = fmt::format("Importado {} ({} clicks, {} TPS)", bestPath.filename().string(), downs, best.tps ? best.tps : getTps());
    if (best.level != levelName && !best.level.empty()) msg += fmt::format(" - ojo: es de '{}'", best.level);
    return true;
}

static void refreshLabels() {
    if (g_fp) {
        std::map<int,int, std::greater<int>> m;
        size_t lim = (g.mode == BotState::Playing) ? g.next : g.clicks.size();   // en Replay suben conforme ocurren
        for (size_t i = 0; i < lim && i < g.clicks.size(); i++) {
            auto& c = g.clicks[i];
            if (c.down && c.fp) m[fpCat(c.fp)]++;
        }
        std::string t;
        if (m.empty()) t = "FP: 0";
        for (auto& [cat, n] : m) {
            if (!t.empty()) t += "\n";
            t += fmt::format("FP {}: {}", fpCatText(cat), n);
        }
        g_fp->setString(t.c_str());
    }
    if (g_status && !g.analyzing) {
        std::string s = g.mode == BotState::Recording ? "GRABANDO"
                      : g.mode == BotState::Playing ? "REPRODUCIENDO" : "";
        if (g.frozen) s += s.empty() ? "FRAME STEPPER" : " | FRAME STEPPER";
        g_status->setString(s.c_str());
    }
}

// notificacion arriba a la derecha cuando un click es FP (se apilan hacia abajo)
static std::vector<Ref<CCLabelBMFont>> s_notes;
static void popup(std::string const& text) {
    auto pl = PlayLayer::get();
    if (!pl) return;
    s_notes.erase(std::remove_if(s_notes.begin(), s_notes.end(),
        [](Ref<CCLabelBMFont>& n) { return !n->getParent(); }), s_notes.end());
    auto win = CCDirector::get()->getWinSize();
    auto l = CCLabelBMFont::create(text.c_str(), "bigFont.fnt");
    l->setScale(0.42f);
    l->setAnchorPoint({1.f, 0.5f});
    l->setPosition({win.width - 18.f, win.height - 50.f - (float)s_notes.size() * 22.f});
    l->setOpacity(0);
    pl->addChild(l, 200);
    s_notes.push_back(Ref<CCLabelBMFont>(l));
    l->runAction(CCSequence::create(
        CCFadeIn::create(0.15f), CCDelayTime::create(1.3f), CCFadeOut::create(0.4f),
        CCRemoveSelf::create(), nullptr));
}

// ---------- Motor de analisis ----------
struct An {
    bool on = false;
    PlayLayer* pl = nullptr;
    CCNode* node = nullptr;
    int tps = 240;
    std::vector<Click> base;          // eventos grabados
    std::vector<Click> ev;            // eventos de la prueba actual
    size_t ei = 0;
    std::vector<size_t> downIdx;      // indices de los clicks "down" a analizar
    std::map<size_t,int> results;     // idx -> ventana
    size_t k = 0;
    enum St { Calib, Advance, Trials, Final } st = Calib;
    std::vector<Click> base0;   // eventos sin desfase
    std::vector<int> offsets = {0, -1, -2, -3, 1, 2, -4};
    size_t oi = 0;
    int offset = 0, bestFrame = -1, bestOff = 0;
    int stall = 0;
    bool yield = false;
    bool pathOnly = false;   // solo calcular la ruta (sin medir FP)
    int farIgnored = 0;      // muertes ignoradas por objeto lejano (diagnostico)
    int warm = 0;            // frames de espera antes de empezar (salir de la pausa)
    bool retried = false;
    std::string deathInfo;   // que mato al jugador (diagnostico)
    BotState::Mode prevMode = BotState::Idle;   // modo del bot antes de analizar
    Ref<CheckpointObject> cp;
    int cpFrame = 0, frame = 0, goal = 0, lastFrame = 0;
    bool died = false;
    int dir = -1, s = -1, a = 0, b = 0;
    long long steps = 0;
    std::map<int, std::pair<float,float>> path;   // frame -> posicion del jugador 1
};
static An an;

static void stopAnalysis(bool ok, std::string const& why = "");

static void buildEvents(size_t di, int shift) {
    an.ev = an.base;
    if (shift == 0) return;
    int upIdx = -1;
    for (size_t j = di + 1; j < an.ev.size(); j++) {
        if (!an.ev[j].down && an.ev[j].button == an.ev[di].button && an.ev[j].p1 == an.ev[di].p1) { upIdx = (int)j; break; }
    }
    an.ev[di].frame = std::max(0, an.ev[di].frame + shift);
    if (upIdx >= 0) an.ev[upIdx].frame = std::max(0, an.ev[upIdx].frame + shift);
    std::stable_sort(an.ev.begin(), an.ev.end(), [](Click const& x, Click const& y) { return x.frame < y.frame; });
}

static void applyOffset(int o) {
    an.offset = o;
    an.base = an.base0;
    for (auto& c : an.base) c.frame = std::max(0, c.frame + o);
}

static void prime(PlayLayer* pl, int F0) {
    an.frame = F0; an.ei = 0; an.died = false;
    std::map<std::pair<int,bool>, bool> held;
    while (an.ei < an.ev.size() && an.ev[an.ei].frame < F0) {
        auto& c = an.ev[an.ei++];
        held[{c.button, c.p1}] = c.down;
    }
    for (auto& [key, h] : held) {
        if (h) {
            g.injecting = true;
            pl->handleButton(true, key.first, key.second);
            g.injecting = false;
        }
    }
}

static bool stepOne(PlayLayer* pl) {
    int before = static_cast<int>(pl->m_gameState.m_currentProgress);
    for (int t = 0; t < 8; t++) {
        while (an.ei < an.ev.size() && an.ev[an.ei].frame <= an.frame) {
            auto& c = an.ev[an.ei++];
            g.injecting = true;
            pl->handleButton(c.down, c.button, c.p1);
            g.injecting = false;
        }
        g.stepping = true;
        pl->update(1.f / an.tps);
        g.stepping = false;
        int after = static_cast<int>(pl->m_gameState.m_currentProgress);
        if (after != before) {
            an.frame += after - before;
            if (an.st != An::Trials && pl->m_player1) {
                an.path[an.frame] = {(float)pl->m_player1->getPositionX(), (float)pl->m_player1->getPositionY()};
            }
            return true;
        }
    }
    return false;
}

static void startTrial(PlayLayer* pl) {
    size_t di = an.downIdx[an.k];
    buildEvents(di, an.s);
    pl->loadFromCheckpoint(an.cp);
    prime(pl, an.cpFrame);
    an.goal = std::min(an.base[di].frame + an.tps, an.lastFrame);
}

// reporte de texto con cada click y su categoria
static void writeReport() {
    if (g.levelName.empty()) return;
    auto path = replaysDir() / fmt::format("reporte_{}_{}.txt", sanitizeName(g.levelName), g.levelId);
    std::ofstream f(path, std::ios::trunc);
    if (!f) return;
    f << "FP Bot Showcaser - reporte de FP\nNivel: " << g.levelName << " (id " << g.levelId << ")\nTPS: " << an.tps << "\n\n";
    std::map<int,int, std::greater<int>> cats;
    int n = 0;
    for (auto& c : g.clicks) {
        if (!c.down) continue;
        n++;
        double t = (double)c.frame / std::max(1, an.tps);
        int mins = (int)(t / 60);
        double secs = t - mins * 60;
        f << "Click " << n << " | paso " << c.frame << " | " << mins << ":" << fmt::format("{:06.3f}", secs);
        if (c.fp) {
            f << " | FP " << fpCatText(fpCat(c.fp)) << " (ventana " << c.win << " pasos)";
            cats[fpCat(c.fp)]++;
        } else {
            f << " | normal";
        }
        f << "\n";
    }
    f << "\nResumen (" << n << " clicks):\n";
    for (auto& [cat, k] : cats) f << "  FP " << fpCatText(cat) << ": " << k << "\n";
    if (cats.empty()) f << "  Ningun FP detectado\n";
    log::info("[FP Bot] reporte guardado en {}", path.string());
}

static void finishAnalysis() {
    int found = 0;
    for (auto& [idx, N] : an.results) {
        g.clicks[idx].win = N;
        g.clicks[idx].fp = hzClass(N, an.tps);
        if (g.clicks[idx].fp) found++;
    }
    saveRec();
    if (!an.pathOnly) writeReport();
    if (an.pathOnly) {   // la ruta solo se actualiza desde el boton Trayectoria
        g_path.clear();
        for (auto& [fr, xy] : an.path) g_path.push_back(CCPoint(xy.first, xy.second));
        savePath();
    }
    auto plDone = an.pl;
    stopAnalysis(true);
    if (plDone && PlayLayer::get() == plDone) rebuildTrajectory(plDone);
    if (an.pathOnly) Notification::create("Trayectoria lista (activala en los ajustes)", NotificationIcon::Success)->show();
    else Notification::create(fmt::format("Analisis listo: {} clicks FP (desfase {}) - reporte guardado", found, an.offset), NotificationIcon::Success)->show();
}

// una micro-tarea de la maquina de estados; false = terminado/abortado
static bool tickInner(PlayLayer* pl);
static bool tick(PlayLayer* pl) {
    if (++an.steps > 30000000) { stopAnalysis(false, "demasiados pasos"); return false; }
    return tickInner(pl);
}

static bool tickInner(PlayLayer* pl) {
    if (an.warm > 0) {
        an.warm--;
        an.yield = true;
        if (an.warm == 0) {
            pl->resetLevel();
            an.ev = an.base;
            prime(pl, 0);
        }
        return true;
    }

    if (an.st == An::Calib) {
        // busca el desfase con el que el replay SI se reproduce sin morir
        if (an.died || an.frame >= an.goal) {
            if (an.died && an.frame < 10 && !an.retried) { an.retried = true; an.warm = 60; an.died = false; return true; }
            int cand = an.offsets[an.oi];
            if (an.frame > an.bestFrame) { an.bestFrame = an.frame; an.bestOff = cand; }
            bool ok = !an.died;
            if (!ok && an.oi + 1 < an.offsets.size()) {
                an.oi++;
                applyOffset(an.offsets[an.oi]);
                pl->resetLevel();
                an.ev = an.base;
                prime(pl, 0);
                return true;
            }
            int use = ok ? cand : an.bestOff;
            if (!ok) {
                Notification::create(fmt::format("Calibracion: el replay muere en el paso {} (mejor desfase {}){}", an.bestFrame, use, an.deathInfo), NotificationIcon::Warning)->show();
            }
            applyOffset(use);
            g.offset = use;
            Mod::get()->setSavedValue<int64_t>("calib-" + g.levelKey, (int64_t)use);
            saveRec();
            pl->resetLevel();
            an.ev = an.base;
            prime(pl, 0);
            an.path.clear();
            if (an.pathOnly) {
                an.goal = an.lastFrame;
                an.st = An::Final;
            } else {
                an.goal = std::max(0, an.base[an.downIdx[0]].frame - PRE);
                an.st = An::Advance;
            }
            return true;
        }
        if (!stepOne(pl)) {
            if (++an.stall > 180) { stopAnalysis(false, "el juego no avanza (calibracion, paso " + std::to_string(an.frame) + ")"); return false; }
            an.yield = true;
            return true;
        }
        an.stall = 0;
        return true;
    }

    if (an.st == An::Advance) {
        if (an.frame >= an.goal) {
            an.cp = pl->createCheckpoint();
            an.cpFrame = an.frame;
            an.dir = -1; an.s = -1; an.a = 0; an.b = 0;
            an.st = An::Trials;
            startTrial(pl);
            return true;
        }
        if (an.died) { stopAnalysis(false, "el replay muere en el paso " + std::to_string(an.frame) + " antes de medir (desfase " + std::to_string(an.offset) + ")" + an.deathInfo); return false; }
        if (!stepOne(pl)) {
            if (++an.stall > 180) { stopAnalysis(false, "el juego no avanza (paso " + std::to_string(an.frame) + ")"); return false; }
            an.yield = true;
            return true;
        }
        an.stall = 0;
        return true;
    }

    if (an.st == An::Final) {
        if (an.frame >= an.goal || an.died) { finishAnalysis(); return false; }
        if (!stepOne(pl)) {
            if (++an.stall > 180) { finishAnalysis(); return false; }
            an.yield = true;
            return true;
        }
        an.stall = 0;
        return true;
    }

    // Trials
    if (an.frame < an.goal && !an.died) {
        if (!stepOne(pl)) {
            if (++an.stall > 180) { stopAnalysis(false, "el juego no avanza (prueba, paso " + std::to_string(an.frame) + ")"); return false; }
            an.yield = true;
            return true;
        }
        an.stall = 0;
        return true;
    }
    bool survived = !an.died;
    if (survived) {
        (an.dir < 0 ? an.a : an.b)++;
        if (std::abs(an.s) < MAXW) { an.s += an.dir; startTrial(pl); return true; }
    }
    if (an.dir < 0) { an.dir = 1; an.s = 1; startTrial(pl); return true; }

    // fin de las pruebas de este click
    an.results[an.downIdx[an.k]] = an.a + an.b + 1;
    an.ev = an.base;
    pl->loadFromCheckpoint(an.cp);
    prime(pl, an.cpFrame);
    an.k++;
    if (an.k >= an.downIdx.size()) { finishAnalysis(); return false; }
    an.goal = std::max(an.cpFrame, an.base[an.downIdx[an.k]].frame - PRE);
    an.st = An::Advance;
    return true;
}

class AnalysisNode : public CCNode {
public:
    static AnalysisNode* create() {
        auto n = new AnalysisNode();
        if (n && n->init()) { n->autorelease(); return n; }
        delete n;
        return nullptr;
    }
    void update(float) override {
        if (!an.on) { this->removeFromParent(); return; }
        auto pl = PlayLayer::get();
        if (!pl || pl != an.pl) { stopAnalysis(false, "saliste del nivel"); return; }
        auto t0 = std::chrono::steady_clock::now();
        while (std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() < 8.0) {
            if (!tick(pl)) break;
            if (an.yield) { an.yield = false; break; }
        }
        if (an.on && g_status) {
            g_status->setString(fmt::format("ANALIZANDO {}/{}", an.k + 1, an.downIdx.size()).c_str());
        }
    }
};

static void stopAnalysis(bool ok, std::string const& why) {
    auto pl = an.pl;
    bool wasOn = an.on;
    an.on = false;
    g.analyzing = false;
    g.stepping = false;
    // volver al modo en que estaba el bot (Replay se conserva; Grabar no, porque se borraria)
    if (wasOn) g.mode = (an.prevMode == BotState::Playing) ? BotState::Playing : BotState::Idle;
    an.cp = nullptr;
    if (an.node && an.node->getParent()) an.node->removeFromParent();
    an.node = nullptr;
    an.pl = nullptr;
    if (!wasOn) return;
    if (!ok) {
        log::warn("[FP Bot] analisis fallido: {}", why);
        Notification::create(why.empty() ? std::string("Analisis cancelado") : "Analisis fallido: " + why, NotificationIcon::Error)->show();
    }
    if (pl && PlayLayer::get() == pl) pl->resetLevel();
    refreshLabels();
}

static bool startAnalysis(PlayLayer* pl, bool pathOnly) {
    if (g.clicks.empty()) {
        Notification::create("No hay grabacion para analizar", NotificationIcon::Error)->show();
        return false;
    }
    an = An();
    an.pathOnly = pathOnly;
    an.tps = getTps();
    an.base = g.clicks;
    std::stable_sort(an.base.begin(), an.base.end(), [](Click const& x, Click const& y) { return x.frame < y.frame; });
    g.clicks = an.base;   // mantener el mismo orden que usa el analisis
    for (size_t i = 0; i < an.base.size(); i++) if (an.base[i].down) an.downIdx.push_back(i);
    if (an.downIdx.empty()) return false;
    an.lastFrame = an.base.back().frame + an.tps / 2;
    if (!pathOnly) for (auto& c : g.clicks) { c.fp = 0; c.win = 0; }
    an.pl = pl;
    an.on = true;
    g.analyzing = true;
    an.prevMode = g.mode;
    g.mode = BotState::Idle;

    an.base0 = an.base;
    applyOffset(0);
    an.ev = an.base;
    an.frame = 0;
    an.goal = an.base.back().frame + an.tps / 4;
    an.st = An::Calib;
    an.warm = 40;   // espera ~0.7 s a que se cierre la pausa; ahi se reinicia el nivel

    auto node = AnalysisNode::create();
    node->scheduleUpdate();
    CCDirector::get()->getRunningScene()->addChild(node);
    an.node = node;
    return true;
}

// ---- Hitboxes de objetos (picos y bloques) cerca del jugador ----
static CCDrawNode* g_objNode = nullptr;
static void drawObjectHitboxes(PlayLayer* pl) {
    if ((!s_objs && !s_player) || !pl->m_objectLayer || !pl->m_player1) {
        if (g_objNode) g_objNode->clear();
        return;
    }
    if (!g_objNode) {
        g_objNode = CCDrawNode::create();
        pl->m_objectLayer->addChild(g_objNode, 950);
    }
    g_objNode->clear();

    // hitbox del jugador: principal (rojo) + interior (verde), solo se dibuja, no cambia la colision
    if (s_player) {
        auto drawPlayer = [&](PlayerObject* pp) {
            CCRect r = pp->getObjectRect();
            drawRectOn(g_objNode, r, s_colMain);
            drawRectOn(g_objNode, shrinkRect(r, kInnerRatio), s_colInner);
        };
        drawPlayer(pl->m_player1);
        if (pl->m_player2 && pl->m_player2->isVisible()) drawPlayer(pl->m_player2);
    }

    // picos y bloques cerca del jugador
    if (s_objs && pl->m_objects) {
        float px = pl->m_player1->getPositionX();
        for (auto obj : CCArrayExt<GameObject*>(pl->m_objects)) {
            if (!obj) continue;
            float ox = obj->getPositionX();
            if (ox < px - 300.f || ox > px + 700.f) continue;
            ccColor4F col;
            if (obj->m_objectType == GameObjectType::Hazard) col = s_colHaz;
            else if (obj->m_objectType == GameObjectType::Solid) col = s_colSolid;
            else continue;
            drawRectOn(g_objNode, obj->getObjectRect(), col);
        }
    }
}

// marcador de color sobre el hitbox del jugador en el momento de un click FP
static void fpMarker(GJBaseGameLayer* gl, int hz) {
    if (!s_fpMarks || !gl->m_objectLayer || !gl->m_player1) return;
    int cat = fpCat(hz);
    ccColor4F col = fpCatColor(cat);
    CCRect r = gl->m_player1->getObjectRect();
    float secs = std::max(2.f, s_trailSec);

    auto node = CCDrawNode::create();
    drawRectOn(node, CCRect(r.origin.x - 3.f, r.origin.y - 3.f, r.size.width + 6.f, r.size.height + 6.f), col);
    node->drawSegment(CCPoint(r.getMidX(), r.getMaxY() + 3.f), CCPoint(r.getMidX(), r.getMaxY() + 22.f), 0.8f, col);
    gl->m_objectLayer->addChild(node, 1100);
    node->runAction(CCSequence::create(CCDelayTime::create(secs), CCRemoveSelf::create(), nullptr));

    auto lbl = CCLabelBMFont::create(("FP " + fpCatShort(cat)).c_str(), "bigFont.fnt");
    lbl->setScale(0.35f);
    lbl->setColor(ccc3((GLubyte)(col.r * 255), (GLubyte)(col.g * 255), (GLubyte)(col.b * 255)));
    lbl->setPosition({r.getMidX(), r.getMaxY() + 32.f});
    gl->m_objectLayer->addChild(lbl, 1101);
    lbl->runAction(CCSequence::create(CCDelayTime::create(secs), CCFadeOut::create(0.4f), CCRemoveSelf::create(), nullptr));
}

// avanza N pasos de fisica exactos (frame stepper)
static void manualStep(PlayLayer* pl, int n) {
    int tps = getTps();
    for (int i = 0; i < n; i++) {
        int before = static_cast<int>(pl->m_gameState.m_currentProgress);
        for (int t = 0; t < 8; t++) {
            g.stepping = true;
            pl->update(1.f / tps);
            g.stepping = false;
            if (static_cast<int>(pl->m_gameState.m_currentProgress) != before) break;
        }
    }
}

// ---- Captura / reproduccion de inputs ----
class $modify(FPGameLayer, GJBaseGameLayer) {
    void update(float dt) {
        if ((g.analyzing || g.frozen) && !g.stepping) return;   // analisis / frame stepper: solo avanza nuestro bucle
        GJBaseGameLayer::update(dt);
    }

    void handleButton(bool down, int button, bool isPlayer1) {
        if (g.mode == BotState::Recording && !g.injecting && !g.analyzing) {
            // misma referencia que el replay: el paso con el que ENTRO processCommands
            int f = (g.inProcess ? g.entry : g.entry + 1) + g.base;
            if (g.dbg < 10) {
                log::info("[FP Bot] graba frame={} (dentro={} entry={} progreso={} down={})",
                    f, g.inProcess, g.entry, static_cast<int>(m_gameState.m_currentProgress), down);
                g.dbg++;
            }
            g.clicks.push_back({f, down, button, isPlayer1, 0, 0});
            if (!down) saveRec();
        }
        GJBaseGameLayer::handleButton(down, button, isPlayer1);
    }

    void processCommands(float dt, bool isHalfTick, bool isLastTick) {
        if (!g.analyzing) trailCapture(this, isHalfTick);
        g.entry = static_cast<int>(m_gameState.m_currentProgress);
        g.inProcess = true;
        if (g.mode == BotState::Playing && !g.analyzing) {
            int now = g.entry + g.base;
            while (g.next < g.clicks.size() && g.clicks[g.next].frame + g.offset + s_manualOff <= now) {
                auto& c = g.clicks[g.next++];
                if (g.dbg < 10) {
                    log::info("[FP Bot] replay frame={} entry={} desfase={}+{}", c.frame, now, g.offset, s_manualOff);
                    g.dbg++;
                }
                g.injecting = true;
                GJBaseGameLayer::handleButton(c.down, c.button, c.p1);
                g.injecting = false;
                if (c.down && c.fp && Mod::get()->getSettingValue<bool>("fp-notification")) popup("FP detectado " + fpCatText(fpCat(c.fp)));
                if (c.down && c.fp) fpMarker(this, c.fp);
                refreshLabels();
            }
        }
        GJBaseGameLayer::processCommands(dt, isHalfTick, isLastTick);
        g.inProcess = false;
    }
};

// al reaparecer en un checkpoint (modo practica): conserva lo grabado hasta ese frame
static void truncateClicks(int now) {
    g.clicks.erase(std::remove_if(g.clicks.begin(), g.clicks.end(),
        [now](Click const& c) { return c.frame >= now; }), g.clicks.end());
    std::map<std::pair<int,bool>, bool> held;
    for (auto& c : g.clicks) held[{c.button, c.p1}] = c.down;
    for (auto& [key, h] : held) {
        if (h) g.clicks.push_back({now, false, key.first, key.second, 0, 0});   // soltar el boton en el checkpoint
    }
}

// ---- UI en el nivel ----
class $modify(FPPlayLayer, PlayLayer) {
    struct Fields {
        ~Fields() {
            if (g.mode == BotState::Recording) saveRec();
            g.mode = BotState::Idle;
            g.analyzing = false;
            g.stepping = false;
            an.on = false;
            an.cp = nullptr;
            an.node = nullptr;
            an.pl = nullptr;
            g_fp = nullptr;
            g_status = nullptr;
            s_notes.clear();
            g_trail = Trail();      // los nodos mueren con el nivel
            g_trajNode = nullptr;
            g_stepMenu = nullptr;
            g_objNode = nullptr;
            g.frozen = false;
            if (auto d = CCDirector::get()) d->getScheduler()->setTimeScale(1.f);
        }
    };

    bool init(GJGameLevel* lvl, bool a, bool b) {
        g.mode = BotState::Idle;
        g.analyzing = false;
        an.on = false;
        g.next = 0;
        g.base = 0;
        g.cps.clear();
        g.levelKey = recKey(lvl);
        g.levelId = (int)lvl->m_levelID;
        g.levelName = std::string(lvl->m_levelName);
        loadRec();
        loadPath();
        loadSettings();
        g_fp = nullptr;
        g_status = nullptr;
        g_stepMenu = nullptr;
        g_objNode = nullptr;
        g.frozen = false;
        s_notes.clear();
        g_trail = Trail();
        g_trajNode = nullptr;

        if (!PlayLayer::init(lvl, a, b)) return false;
        auto win = CCDirector::get()->getWinSize();

        g_status = CCLabelBMFont::create("", "goldFont.fnt");
        g_status->setScale(0.4f);
        g_status->setAnchorPoint({0.f, 1.f});
        g_status->setPosition({6.f, win.height - 64.f});
        g_status->setZOrder(100);
        this->addChild(g_status);

        g_fp = CCLabelBMFont::create("", "chatFont.fnt");
        g_fp->setScale(0.5f);
        g_fp->setAnchorPoint({0.f, 1.f});
        g_fp->setPosition({6.f, win.height - 76.f});
        g_fp->setZOrder(100);
        this->addChild(g_fp);

        // botones manuales (opcionales, desactivados por defecto)
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->setZOrder(1000);
        menu->setTouchPriority(-600);
        menu->setVisible(Mod::get()->getSettingValue<bool>("manual-buttons"));
        for (int i = 0; i < 5; i++) {
            auto spr = ButtonSprite::create((FPS_LIST[i] == 90 ? std::string("+60-120") : std::to_string(FPS_LIST[i])).c_str(), 40, true, "bigFont.fnt", "GJ_button_04.png", 20.f, 0.5f);
            spr->setOpacity(150);
            auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(FPPlayLayer::onFPTag));
            btn->setTag(FPS_LIST[i]);
            btn->setPosition({win.width - 30.f, 20.f + i * 24.f});
            menu->addChild(btn);
        }
        this->addChild(menu);

        // frame stepper: pausa / +1 paso / +10 pasos
        auto sm = CCMenu::create();
        sm->setPosition({0.f, 0.f});
        sm->setZOrder(1000);
        sm->setTouchPriority(-600);
        auto mkS = [&](char const* t, SEL_MenuHandler cb, float x) {
            auto spr = ButtonSprite::create(t, 40, true, "goldFont.fnt", "GJ_button_04.png", 22.f, 0.5f);
            spr->setOpacity(170);
            auto b = CCMenuItemSpriteExtra::create(spr, this, cb);
            b->setPosition({x, 26.f});
            sm->addChild(b);
        };
        mkS("||", menu_selector(FPPlayLayer::onFPFreeze), 75.f);
        mkS("+1", menu_selector(FPPlayLayer::onFPStep1), 135.f);
        mkS("+10", menu_selector(FPPlayLayer::onFPStep10), 195.f);
        sm->setVisible(s_stepper);
        this->addChild(sm);
        g_stepMenu = sm;

        refreshLabels();
        rebuildTrajectory(this);
        applySpeed();
        return true;
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);
        applySpeed();
        drawObjectHitboxes(this);
    }

    void onFPFreeze(CCObject*) { g.frozen = !g.frozen; refreshLabels(); }
    void onFPStep1(CCObject*) { g.frozen = true; manualStep(this, 1); refreshLabels(); }
    void onFPStep10(CCObject*) { g.frozen = true; manualStep(this, 10); refreshLabels(); }

    void onFPTag(CCObject* o) {
        int fps = static_cast<CCNode*>(o)->getTag();
        for (int i = (int)g.clicks.size() - 1; i >= 0; i--) {
            if (g.clicks[i].down) { g.clicks[i].fp = fps; break; }
        }
        saveRec();
        refreshLabels();
    }

    // anota en que frame ABSOLUTO se creo cada checkpoint (el modo practica no depende de que el juego lo recuerde)
    CheckpointObject* createCheckpoint() {
        auto cp = PlayLayer::createCheckpoint();
        if (cp && !g.analyzing) g.cps[cp] = static_cast<int>(m_gameState.m_currentProgress) + g.base;
        return cp;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        applySpeed();
        int now = static_cast<int>(m_gameState.m_currentProgress);   // progreso del juego justo despues de reaparecer
        g.entry = now - 1;

        // frame absoluto al que se reaparece: el del ultimo checkpoint (practica) o 0
        int cpAbs = -1;
        if (!g.analyzing && m_isPracticeMode && m_checkpointArray && m_checkpointArray->count() > 0) {
            auto cp = static_cast<CheckpointObject*>(m_checkpointArray->lastObject());
            auto it = g.cps.find(cp);
            if (it != g.cps.end()) cpAbs = it->second;
        }
        g.base = (cpAbs >= 0) ? cpAbs - now : 0;
        int abs = now + g.base;
        if (!g.analyzing && m_isPracticeMode) {
            log::info("[FP Bot] reaparece en practica: progreso={} checkpoint={} base={} frame={} eventos={}",
                now, cpAbs, g.base, abs, g.clicks.size());
        }

        if (g.mode == BotState::Recording && !g.analyzing) {
            if (cpAbs >= 0) { truncateClicks(abs); saveRec(); }                          // practica: sigue desde el checkpoint
            else if (m_isPracticeMode && now > 0) { truncateClicks(now); saveRec(); }   // practica sin dato del checkpoint
            else g.clicks.clear();                                                      // normal: nueva grabacion desde 0
        }
        trailReset();
        g.next = 0;
        if (g.mode == BotState::Playing && !g.analyzing && abs > 0) {
            while (g.next < g.clicks.size() && g.clicks[g.next].frame + g.offset < abs) g.next++;
        }
        refreshLabels();
    }

    // durante el analisis la muerte y la meta no deben ejecutarse de verdad
    void destroyPlayer(PlayerObject* p, GameObject* o) {
        if (g.analyzing) {
            // un objeto a >150 unidades del jugador no puede haberlo tocado: no es una muerte real
            // (por ejemplo el pico anti-trampas de GD, que vive en (1,325))
            if (o && p) {
                float dx = std::abs(o->getPositionX() - p->getPositionX());
                float dy = std::abs(o->getPositionY() - p->getPositionY());
                if (dx > 150.f || dy > 150.f) {
                    if (an.farIgnored < 5) {
                        log::warn("[FP Bot] muerte ignorada (objeto lejano): obj {} tipo {} en ({:.0f},{:.0f}), jugador ({:.0f},{:.0f}), paso {}",
                            (int)o->m_objectID, (int)o->m_objectType, o->getPositionX(), o->getPositionY(),
                            p->getPositionX(), p->getPositionY(), an.frame);
                    }
                    an.farIgnored++;
                    return;
                }
            }
            if (!an.died) {
                an.deathInfo = fmt::format(" [{} / jugador ({:.0f},{:.0f})]",
                    o ? fmt::format("obj {} tipo {} en ({:.0f},{:.0f})", (int)o->m_objectID, (int)o->m_objectType, o->getPositionX(), o->getPositionY())
                      : std::string("sin objeto"),
                    p ? p->getPositionX() : 0.f, p ? p->getPositionY() : 0.f);
                log::warn("[FP Bot] muerte durante el analisis en el paso {}{}", an.frame, an.deathInfo);
            }
            an.died = true;
            return;
        }
        PlayLayer::destroyPlayer(p, o);
    }

    void levelComplete() {
        if (g.analyzing) return;
        PlayLayer::levelComplete();
        if (g.mode == BotState::Recording) {
            saveRec();
            g.mode = BotState::Idle;
            refreshLabels();
        }
    }
};

// ---- Selector de replays: elegir cualquier grabacion para el nivel actual ----
struct ReplayEntry {
    std::filesystem::path path;
    bool isGdr2 = false;
    std::string level;
    int clicks = 0;
    int events = 0;
    int lastFrame = 0;
};

static std::vector<ReplayEntry> listReplays() {
    std::vector<ReplayEntry> out;
    std::error_code ec;
    for (auto& e : std::filesystem::directory_iterator(replaysDir(), ec)) {
        if (e.path().extension() != ".fpr") continue;
        int id, off;
        std::string name;
        std::vector<Click> v;
        if (!readRecFile(e.path(), id, name, off, &v) || v.empty()) continue;
        ReplayEntry r;
        r.path = e.path();
        r.level = name;
        r.events = (int)v.size();
        r.lastFrame = v.back().frame;
        for (auto& c : v) if (c.down) r.clicks++;
        out.push_back(r);
    }
    for (auto& f : findReplays()) {
        auto r2 = parseGdr2(f);
        if (!r2.ok) continue;
        ReplayEntry r;
        r.path = f;
        r.isGdr2 = true;
        r.level = r2.level;
        r.events = (int)r2.clicks.size();
        r.lastFrame = r2.clicks.back().frame;
        for (auto& c : r2.clicks) if (c.down) r.clicks++;
        out.push_back(r);
    }
    auto mtime = [](std::filesystem::path const& p) {
        std::error_code e;
        return std::filesystem::last_write_time(p, e);
    };
    std::sort(out.begin(), out.end(), [&](ReplayEntry const& a, ReplayEntry const& b) {
        return mtime(a.path) > mtime(b.path);
    });
    if (out.size() > 60) out.resize(60);
    return out;
}

// carga el replay elegido como grabacion de ESTE nivel (se guarda como archivo nuevo; el original no se toca)
static void useReplay(ReplayEntry const& e) {
    std::vector<Click> v;
    std::string lvName;
    int off = 0, tps = 0;
    if (e.isGdr2) {
        auto r = parseGdr2(e.path);
        if (!r.ok) { Notification::create("No se pudo leer ese replay", NotificationIcon::Error)->show(); return; }
        v = r.clicks; tps = r.tps; lvName = r.level;
    } else {
        int id;
        if (!readRecFile(e.path, id, lvName, off, &v) || v.empty()) {
            Notification::create("No se pudo leer ese replay", NotificationIcon::Error)->show();
            return;
        }
    }
    g.clicks = v;
    g.next = 0;
    g.offset = off;
    g.recFile.clear();
    if (tps > 0) Mod::get()->setSettingValue<int64_t>("tps", tps);
    saveRec();
    refreshLabels();
    if (auto pl2 = PlayLayer::get()) rebuildTrajectory(pl2);
    std::string msg = fmt::format("Replay cargado para este nivel ({} clicks)", (int)std::count_if(v.begin(), v.end(), [](Click const& c) { return c.down; }));
    if (!lvName.empty() && lvName != g.levelName) msg += fmt::format(" - era de '{}'", lvName);
    Notification::create(msg, NotificationIcon::Success)->show();
}

class ReplayPicker : public CCLayer {
public:
    std::vector<ReplayEntry> m_items;
    int m_page = 0;
    int m_pending = -1;   // fila que espera confirmacion para borrarse
    CCMenu* m_menu = nullptr;
    CCLabelBMFont* m_pageLabel = nullptr;
    static constexpr int PER_PAGE = 5;

    static ReplayPicker* create() {
        auto r = new ReplayPicker();
        if (r && r->init()) { r->autorelease(); return r; }
        delete r;
        return nullptr;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        m_items = listReplays();
        auto win = CCDirector::get()->getWinSize();

        this->addChild(CCLayerColor::create(ccc4(0, 0, 0, 170), win.width, win.height));
        auto panel = extension::CCScale9Sprite::create("GJ_square01.png");
        panel->setContentSize({340.f, 250.f});
        panel->setPosition({win.width / 2, win.height / 2});
        this->addChild(panel);

        auto title = CCLabelBMFont::create("Elegir replay para este nivel", "goldFont.fnt");
        title->setScale(0.6f);
        title->setPosition({win.width / 2, win.height / 2 + 105.f});
        this->addChild(title);

        // menu de botones (prioridad alta) y menu que se come los toques de afuera
        m_menu = CCMenu::create();
        m_menu->setPosition({0.f, 0.f});
        m_menu->setTouchPriority(-700);
        this->addChild(m_menu, 10);

        auto blocker = CCMenu::create();
        blocker->setPosition({0.f, 0.f});
        blocker->setTouchPriority(-690);
        auto big = CCMenuItem::create();
        big->setContentSize(win);
        big->setPosition({win.width / 2, win.height / 2});
        blocker->addChild(big);
        this->addChild(blocker, 5);

        m_pageLabel = CCLabelBMFont::create("", "chatFont.fnt");
        m_pageLabel->setScale(0.6f);
        m_pageLabel->setPosition({win.width / 2, win.height / 2 - 100.f});
        this->addChild(m_pageLabel, 11);

        rebuild();
        return true;
    }

    void rebuild() {
        m_menu->removeAllChildren();
        auto win = CCDirector::get()->getWinSize();
        int pages = std::max(1, ((int)m_items.size() + PER_PAGE - 1) / PER_PAGE);
        m_page = std::clamp(m_page, 0, pages - 1);
        m_pageLabel->setString(fmt::format("{}/{}  ({} replays)", m_page + 1, pages, m_items.size()).c_str());

        if (m_items.empty()) {
            auto l = CCLabelBMFont::create("No hay replays guardados", "chatFont.fnt");
            l->setPosition({win.width / 2, win.height / 2});
            m_menu->addChild(l);
        }
        for (int i = 0; i < PER_PAGE; i++) {
            int idx = m_page * PER_PAGE + i;
            if (idx >= (int)m_items.size()) break;
            auto& e = m_items[idx];
            std::string text = fmt::format("{}{} | {} clicks | {} pasos | {}", e.isGdr2 ? "[gdr2] " : "", e.level.empty() ? "?" : e.level,
                                           e.clicks, e.lastFrame, e.path.filename().string());
            if (text.size() > 46) text = text.substr(0, 46) + "..";
            bool pending = (m_pending == idx);
            auto spr = ButtonSprite::create(text.c_str(), 262, true, "chatFont.fnt", "GJ_button_04.png", 26.f, 0.6f);
            auto btn = CCMenuItemSpriteExtra::create(spr, this, menu_selector(ReplayPicker::onPickReplay));
            btn->setTag(idx);
            btn->setPosition({win.width / 2 - 22.f, win.height / 2 + 68.f - i * 32.f});
            m_menu->addChild(btn);
            if (!e.isGdr2) {   // solo se pueden borrar las grabaciones del mod (.fpr), nunca los .gdr2 de otros bots
                auto dspr = ButtonSprite::create(pending ? "Borrar?" : "X", pending ? 56 : 28, true, "goldFont.fnt", "GJ_button_06.png", 26.f, 0.6f);
                auto dbtn = CCMenuItemSpriteExtra::create(dspr, this, menu_selector(ReplayPicker::onDeleteReplay));
                dbtn->setTag(idx);
                dbtn->setPosition({win.width / 2 + (pending ? 148.f : 160.f), win.height / 2 + 68.f - i * 32.f});
                m_menu->addChild(dbtn);
            }
        }
        auto mkNav = [&](char const* t, SEL_MenuHandler cb, float dx) {
            auto spr = ButtonSprite::create(t, 40, true, "goldFont.fnt", "GJ_button_01.png", 26.f, 0.6f);
            auto b = CCMenuItemSpriteExtra::create(spr, this, cb);
            b->setPosition({win.width / 2 + dx, win.height / 2 - 100.f});
            m_menu->addChild(b);
        };
        mkNav("<", menu_selector(ReplayPicker::onPrevPage), -90.f);
        mkNav(">", menu_selector(ReplayPicker::onNextPage), 90.f);
        auto close = ButtonSprite::create("Cerrar", 90, true, "goldFont.fnt", "GJ_button_06.png", 26.f, 0.6f);
        auto cb = CCMenuItemSpriteExtra::create(close, this, menu_selector(ReplayPicker::onCloseReplay));
        cb->setPosition({win.width / 2 + 125.f, win.height / 2 + 105.f});
        m_menu->addChild(cb);
    }

    void onPickReplay(CCObject* o) {
        int idx = static_cast<CCNode*>(o)->getTag();
        if (idx >= 0 && idx < (int)m_items.size()) useReplay(m_items[idx]);
        this->removeFromParent();
    }
    void onDeleteReplay(CCObject* o) {
        int idx = static_cast<CCNode*>(o)->getTag();
        if (idx < 0 || idx >= (int)m_items.size()) return;
        if (m_pending != idx) { m_pending = idx; rebuild(); return; }   // primer toque: pide confirmacion
        auto e = m_items[idx];
        if (!e.isGdr2) {
            std::error_code ec;
            std::filesystem::remove(e.path, ec);
            if (!ec) {
                if (g.recFile == e.path.string()) {   // se borro la grabacion que estaba cargada
                    g.clicks.clear();
                    g.recFile.clear();
                    g.next = 0;
                    refreshLabels();
                    if (auto pl = PlayLayer::get()) rebuildTrajectory(pl);
                }
                m_items.erase(m_items.begin() + idx);
                Notification::create("Replay borrado", NotificationIcon::Success)->show();
            } else {
                Notification::create("No se pudo borrar el archivo", NotificationIcon::Error)->show();
            }
        }
        m_pending = -1;
        rebuild();
    }
    void onPrevPage(CCObject*) { m_page--; m_pending = -1; rebuild(); }
    void onNextPage(CCObject*) { m_page++; m_pending = -1; rebuild(); }
    void onCloseReplay(CCObject*) { this->removeFromParent(); }
};

// ---- Acciones del bot (las usa el panel del menu de pausa) ----
static void actRec() {
    g.mode = BotState::Recording; g.clicks.clear(); g.next = 0; g.recFile.clear(); g.dbg = 0;
    Notification::create("Grabando: reinicia el nivel (en practica sigue desde el checkpoint)", NotificationIcon::Info)->show();
    refreshLabels();
}
static void actStop() {
    if (g.mode == BotState::Recording) {
        saveRec();
        logRec("grabacion guardada");
        Notification::create("Guardado: " + std::filesystem::path(g.recFile).filename().string(), NotificationIcon::Success)->show();
    }
    g.mode = BotState::Idle;
    refreshLabels();
}
static void actPlay() {
    if (g.clicks.empty()) {
        Notification::create("No hay grabacion", NotificationIcon::Error)->show();
        return;
    }
    g.mode = BotState::Playing; g.next = 0; g.dbg = 0;
    Notification::create("Replay: reinicia el nivel", NotificationIcon::Info)->show();
    refreshLabels();
}
static void actReplays() {
    if (!PlayLayer::get()) return;
    auto picker = ReplayPicker::create();
    if (picker) CCDirector::get()->getRunningScene()->addChild(picker, 9999);
}
static void actImport() {
    auto pl = PlayLayer::get();
    if (!pl) return;
    std::string msg;
    bool ok = importReplay(std::string(pl->m_level->m_levelName), msg);
    Notification::create(msg, ok ? NotificationIcon::Success : NotificationIcon::Error)->show();
    refreshLabels();
}
// devuelve true si el analisis arranco (entonces hay que cerrar la pausa)
static bool actAnalyze(bool pathOnly) {
    auto pl = PlayLayer::get();
    if (!pl) return false;
    if (pl->m_isPracticeMode) {
        Notification::create(pathOnly ? "Desactiva el modo practica para calcular la trayectoria"
                                      : "Desactiva el modo practica para analizar", NotificationIcon::Error)->show();
        return false;
    }
    if (!startAnalysis(pl, pathOnly)) return false;
    Notification::create(pathOnly ? "Calculando trayectoria..." : "Analizando frames perfect...", NotificationIcon::Loading)->show();
    return true;
}

// ---- Panel unico del mod (se abre con el boton "FP Bot" de la pausa) ----
static char const* const kToggleKeys[6] = {"hitbox-trail", "hb-player", "show-trajectory", "fp-markers", "frame-stepper", "hb-objects"};
static char const* const kToggleNames[6] = {"Hitbox trail", "Hitbox jugador", "Trayectoria", "Marcadores FP", "Frame stepper", "Hitbox objetos"};

class FPPanel : public CCLayer {
public:
    Ref<PauseLayer> m_pause;
    CCMenu* m_menu = nullptr;
    CCLabelBMFont* m_info = nullptr;
    CCLabelBMFont* m_speed = nullptr;

    static FPPanel* create(PauseLayer* p) {
        auto r = new FPPanel();
        r->m_pause = p;
        if (r->init()) { r->autorelease(); return r; }
        delete r;
        return nullptr;
    }

    CCMenuItemSpriteExtra* mkBtn(char const* t, SEL_MenuHandler cb, float x, float y, int w = 112, char const* tex = "GJ_button_01.png") {
        auto spr = ButtonSprite::create(t, w, true, "goldFont.fnt", tex, 26.f, 0.55f);
        auto b = CCMenuItemSpriteExtra::create(spr, this, cb);
        b->setPosition({x, y});
        m_menu->addChild(b);
        return b;
    }

    bool init() override {
        if (!CCLayer::init()) return false;
        auto win = CCDirector::get()->getWinSize();
        float cx = win.width / 2, cy = win.height / 2;

        this->addChild(CCLayerColor::create(ccc4(0, 0, 0, 170), win.width, win.height));
        auto panel = extension::CCScale9Sprite::create("GJ_square01.png");
        panel->setContentSize({410.f, 270.f});
        panel->setPosition({cx, cy});
        this->addChild(panel);

        m_menu = CCMenu::create();
        m_menu->setPosition({0.f, 0.f});
        m_menu->setTouchPriority(-700);
        this->addChild(m_menu, 10);
        auto blocker = CCMenu::create();
        blocker->setPosition({0.f, 0.f});
        blocker->setTouchPriority(-690);
        auto big = CCMenuItem::create();
        big->setContentSize(win);
        big->setPosition({cx, cy});
        blocker->addChild(big);
        this->addChild(blocker, 5);

        auto title = CCLabelBMFont::create("FP BOT SHOWCASER", "goldFont.fnt");
        title->setScale(0.6f);
        title->setPosition({cx, cy + 118.f});
        this->addChild(title, 11);
        m_info = CCLabelBMFont::create("", "chatFont.fnt");
        m_info->setScale(0.6f);
        m_info->setPosition({cx, cy + 98.f});
        this->addChild(m_info, 11);

        // acciones
        mkBtn("Grabar", menu_selector(FPPanel::onRecP), cx - 125.f, cy + 70.f);
        mkBtn("Parar", menu_selector(FPPanel::onStopP), cx, cy + 70.f);
        mkBtn("Replay", menu_selector(FPPanel::onPlayP), cx + 125.f, cy + 70.f);
        mkBtn("Replays", menu_selector(FPPanel::onReplaysP), cx - 125.f, cy + 40.f);
        mkBtn("Importar", menu_selector(FPPanel::onImportP), cx, cy + 40.f);
        mkBtn("Analizar", menu_selector(FPPanel::onAnalyzeP), cx + 125.f, cy + 40.f, 112, "GJ_button_02.png");
        mkBtn("Trayectoria", menu_selector(FPPanel::onTrajP), cx - 62.f, cy + 10.f, 140);
        mkBtn("Ajustes", menu_selector(FPPanel::onSettingsP), cx + 78.f, cy + 10.f, 100);

        // interruptores (cambian los ajustes del mod al instante)
        for (int i = 0; i < 6; i++) {
            float x = cx + (i < 3 ? -170.f : 20.f);
            float y = cy - 24.f - (i % 3) * 26.f;
            auto t = CCMenuItemToggler::createWithStandardSprites(this, menu_selector(FPPanel::onToggleSetting), 0.55f);
            t->setTag(i);
            t->toggle(Mod::get()->getSettingValue<bool>(kToggleKeys[i]));
            t->setPosition({x, y});
            m_menu->addChild(t);
            auto l = CCLabelBMFont::create(kToggleNames[i], "bigFont.fnt");
            l->setScale(0.32f);
            l->setAnchorPoint({0.f, 0.5f});
            l->setPosition({x + 20.f, y});
            this->addChild(l, 11);
        }

        // speedhack
        m_speed = CCLabelBMFont::create("", "bigFont.fnt");
        m_speed->setScale(0.34f);
        m_speed->setAnchorPoint({0.f, 0.5f});
        m_speed->setPosition({cx - 185.f, cy - 108.f});
        this->addChild(m_speed, 11);
        mkBtn("0.25x", menu_selector(FPPanel::onSpeed), cx - 20.f, cy - 108.f, 60)->setTag(25);
        mkBtn("0.5x", menu_selector(FPPanel::onSpeed), cx + 50.f, cy - 108.f, 60)->setTag(50);
        mkBtn("1x", menu_selector(FPPanel::onSpeed), cx + 120.f, cy - 108.f, 60)->setTag(100);

        auto close = ButtonSprite::create("Cerrar", 80, true, "goldFont.fnt", "GJ_button_06.png", 24.f, 0.55f);
        auto cb = CCMenuItemSpriteExtra::create(close, this, menu_selector(FPPanel::onCloseP));
        cb->setPosition({cx + 150.f, cy - 108.f + 0.f});
        // el boton cerrar va arriba a la derecha para no chocar con los de velocidad
        cb->setPosition({cx + 160.f, cy + 118.f});
        m_menu->addChild(cb);

        refreshInfo();
        updateSpeed();
        return true;
    }

    void refreshInfo() {
        int downs = 0;
        for (auto& c : g.clicks) if (c.down) downs++;
        std::string lvl = g.levelName.size() > 22 ? g.levelName.substr(0, 22) + ".." : g.levelName;
        char const* mode = g.mode == BotState::Recording ? "GRABANDO" : g.mode == BotState::Playing ? "REPLAY" : "libre";
        m_info->setString(fmt::format("{} | {} clicks | desfase {} | {}", lvl, downs, g.offset, mode).c_str());
    }
    void updateSpeed() {
        m_speed->setString(fmt::format("Speedhack: {:.2f}x", Mod::get()->getSettingValue<double>("speedhack")).c_str());
    }

    void onRecP(CCObject*) { actRec(); refreshInfo(); }
    void onStopP(CCObject*) { actStop(); refreshInfo(); }
    void onPlayP(CCObject*) { actPlay(); refreshInfo(); }
    void onImportP(CCObject*) { actImport(); refreshInfo(); }
    void onReplaysP(CCObject*) { actReplays(); this->removeFromParent(); }
    void onSettingsP(CCObject*) { openSettingsPopup(Mod::get(), false); this->removeFromParent(); }
    void onAnalyzeP(CCObject*) {
        if (actAnalyze(false)) m_pause->onResume(nullptr);
        this->removeFromParent();
    }
    void onTrajP(CCObject*) {
        if (actAnalyze(true)) m_pause->onResume(nullptr);
        this->removeFromParent();
    }
    void onToggleSetting(CCObject* o) {
        auto t = static_cast<CCMenuItemToggler*>(o);
        bool on = !t->isToggled();   // el estado nuevo (el interruptor cambia despues del callback)
        Mod::get()->setSettingValue<bool>(kToggleKeys[t->getTag()], on);
    }
    void onSpeed(CCObject* o) {
        double v = static_cast<CCNode*>(o)->getTag() / 100.0;
        Mod::get()->setSettingValue<double>("speedhack", v);
        updateSpeed();
    }
    void onCloseP(CCObject*) { this->removeFromParent(); }
};

// ---- Menu de pausa: un solo boton que abre el panel ----
class $modify(FPPauseLayer, PauseLayer) {
    void customSetup() {
        PauseLayer::customSetup();
        CCDirector::get()->getScheduler()->setTimeScale(1.f);   // el menu de pausa va a velocidad normal
        auto win = CCDirector::get()->getWinSize();
        auto menu = CCMenu::create();
        menu->setPosition({0.f, 0.f});
        menu->setZOrder(1000);
        menu->setTouchPriority(-600);
        auto spr = ButtonSprite::create("FP Bot", 80, true, "goldFont.fnt", "GJ_button_01.png", 28.f, 0.6f);
        auto b = CCMenuItemSpriteExtra::create(spr, this, menu_selector(FPPauseLayer::onFPPanel));
        b->setPosition({win.width - 55.f, win.height - 40.f});
        menu->addChild(b);
        this->addChild(menu);
    }
    void onFPPanel(CCObject*) {
        auto panel = FPPanel::create(this);
        if (panel) CCDirector::get()->getRunningScene()->addChild(panel, 9998);
    }
};
