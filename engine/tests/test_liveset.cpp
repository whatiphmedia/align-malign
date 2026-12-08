// Milestone 4.2: the Live set model (Remote Script -> plugin): ARA sequence -> Live track, the solo rule, instances, tree.
#include "am/ara/live_set.h"
#include <cstdio>
using namespace am::ara;

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++fails; }

static LiveNode node(const char* id, const char* name, const char* kind, int idx, const char* parent, std::vector<std::string> kids = {}) {
    LiveNode n; n.id = id; n.name = name; n.kind = kind; n.idx = idx; n.parent = parent; n.kids = std::move(kids); return n;
}

int main() {
    std::printf("Live set (4.2)\n");
    LiveSet s;
    s.nodes = { node("t0", "G", "group", 0, "main", { "t1", "t2" }), node("t1", "Lead", "audio", 1, "t0"), node("t2", "Double", "audio", 2, "t0"),
                node("t3", "Beat", "audio", 3, "main"), node("t4", "Double", "audio", 4, ""), node("r0", "A-Return A", "return", 0, "main", { "t0", "t1", "t2", "t3" }),
                node("main", "Main", "main", 0, "", { "t0", "t3", "r0" }) };
    s.nodes[2].inst = { { 102, 4096, "Auto Malign ARA" } };
    s.nodes[6].inst = { { 106, 5120, "Auto Malign ARA" } };

    check(sequenceTrackName("2-Double") == "Double" && sequenceTrackName("3-Beat - Lane 1") == "Beat" && sequenceTrackName("Beat") == "Beat", "sequence names: prefix and lane suffix dropped");
    check(s.sequenceTrack("2-Double", 2 * 65536) == &s.nodes[2], "sequence -> track by index (0-based) when the name agrees");
    check(s.sequenceTrack("4-Beat", 4 * 65536) == &s.nodes[3], "sequence -> track by index (1-based) when the name agrees");
    check(s.sequenceTrack("2-Lead - Lane 1", 1 * 65536 + 1) == &s.nodes[1], "take lane -> its track");
    check(s.sequenceTrack("9-Beat", 9 * 65536) == &s.nodes[3], "index off, unique name -> by name");
    check(s.sequenceTrack("9-Double", 9 * 65536) == nullptr, "index off, two tracks with the name -> unknown");

    const LiveNode* where = nullptr;
    auto* i = s.inst(102, &where);
    check(i != nullptr && i->lup == 4096 && where == &s.nodes[2], "instance by Link ID -> L_up and track");
    check(s.inst(999) == nullptr, "unknown Link ID");

    check(!s.soloDry("2-Double", 2 * 65536, false) && !s.mainFxOff(false), "no solo: everything processed");
    s.anySolo = 1; s.nodes[2].solo = s.nodes[2].es = 1;
    check(s.soloDry("2-Double", 2 * 65536, false), "solo Double, Process on solo OFF: its regions play dry");
    check(!s.soloDry("1-Lead", 1 * 65536, false), "the lead (not soloed, muted by Live) is left alone");
    check(!s.soloDry("2-Double", 2 * 65536, true), "Process on solo ON: processed");
    check(s.soloDry("7-Unknown", 7 * 65536, false), "unmapped sequence while anySolo: dry");
    check(s.mainFxOff(false) && !s.mainFxOff(true), "Main FX out while anySolo (OFF), in with ON");

    const auto t = s.tree();
    std::printf("%s", t.c_str());
    check(t.rfind("Main [main]", 0) == 0 && t.find("    Double [audio] solo=1 eff=1") != std::string::npos && t.find("L_up=4096") != std::string::npos
              && t.find("(fed by the sends of 4 tracks)") != std::string::npos && t.find("(not on Main) Double") != std::string::npos,
          "tree: Main on top, nesting, L_up, returns, tracks not on Main");
    std::printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
