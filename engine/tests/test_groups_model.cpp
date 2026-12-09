// Milestone 4.3: the groups model (tags read once, renames, JSON, applyTo, graph from the model + the Live routing).
#include "am/ara/groups.h"
#include <cstdio>
#include <algorithm>
using namespace am::ara;
using am::studio::TrackState; using am::studio::NodeLevel; using am::studio::ProjectState; using am::studio::SessionGraph;

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++fails; }

static LiveNode lnode(const char* id, const char* name, const char* kind, int idx, const char* parent, std::vector<std::string> kids = {}) {
    LiveNode n; n.id = id; n.name = name; n.kind = kind; n.idx = idx; n.parent = parent; n.kids = std::move(kids); return n;
}
static bool has(const std::vector<int>& v, int x) { return std::find(v.begin(), v.end(), x) != v.end(); }
static const GraphRow* rowOf(const std::vector<GraphRow>& rows, const std::string& key) { for (auto& r : rows) if (r.key == key) return &r; return nullptr; }

int main() {
    std::printf("Groups model (4.3)\n");

    // 1. new clips
    {
        GroupsModel m; bool added = false;
        auto& a = m.clip("src:1", "Vox [lead]", &added);
        check(a.role == TrackState::Lead && added, "tag [lead] -> Lead, added");
        check(!m.groups.empty() && m.groups[0].name == "Vocal group" && a.group == m.groups[0].id, "vocal role joins the auto-made 'Vocal group'");
        auto& d = m.clip("src:2", "Dbl [double]", &added);
        check(d.role == TrackState::Double && d.group == m.groups[0].id && added && m.groups.size() == 1, "[double] -> Double, same group, no second group");
        auto& b = m.clip("src:3", "Beat [beat]", &added);
        check(b.role == TrackState::Beat && b.group == -1 && added, "[beat] -> Beat, group -1");
        auto& o = m.clip("src:4", "Vox 3", &added);
        check(o.role == TrackState::Other && o.group == m.groups[0].id && added, "untagged -> Other, vocal group");
        m.clip("src:1", "Vox [lead]", &added);
        check(!added && m.clips.size() == 4, "added is false the second time, no duplicate");

        // 2. tags not re-read
        m.findClip("src:1")->role = TrackState::Beat;
        m.clip("src:1", "Vox [lead]");
        check(m.findClip("src:1")->role == TrackState::Beat, "tags are not re-read: role stays Beat");
    }

    // 3. rename
    {
        GroupsModel m; m.clip("src:1", "Lead"); m.clip("src:2", "Double"); m.findClip("src:2")->ref = "src:1"; m.findClip("src:1")->correct = false;
        bool added = true;
        auto& c = m.clip("src:1", "Lead renamed", &added);
        check(!added && c.name == "Lead renamed" && !c.correct && m.clips.size() == 2, "same key, new name keeps the settings");
        auto& e = m.clip("src:9", "Lead renamed", &added);
        check(!added && e.key == "src:9" && !e.correct && m.clips.size() == 2, "new key + unique existing name takes over the old entry");
        check(m.findClip("src:2")->ref == "src:9", "refs to the old key follow the takeover");
    }

    // 4. node rename by Live id
    {
        GroupsModel m; bool added = false;
        auto& mn = m.node("main", "Main", "main", &added);
        check(mn.key == "live:main" && !mn.repair && added, "main key live:main, repair false");
        auto& b = m.node("audio", "Bass", "t3", &added);
        check(b.repair && added && b.key == "live:audio:Bass", "new audio node: repair true");
        m.findNode("live:audio:Bass")->repair = false;
        auto& r = m.node("audio", "Bass 2", "t3", &added);
        check(!added && !r.repair && r.key == "live:audio:Bass 2" && r.name == "Bass 2" && m.nodes.size() == 2, "renamed node found by Live id keeps settings, key updated");
    }

    // 5. JSON
    {
        GroupsModel m; m.global.processOnSolo = true; m.global.defaultLevelMode = 0; m.global.lookahead = 4096;
        m.clip("src:1", "Lead [lead]"); m.clip("src:2", "Dbl [double]"); m.findClip("src:2")->ref = "src:1"; m.clip("src:3", "Beat [beat]");
        m.addGroup("Second"); m.group(2)->correct = false; m.group(2)->levelMode = -1;
        m.node("main", "Main", "main"); m.node("audio", "Bass \"x\"", "t3").repair = false;
        const std::string j = m.toJson();
        GroupsModel r; check(GroupsModel::fromJson(j, r), "fromJson accepts its own output");
        check(r.toJson() == j, "toJson -> fromJson -> toJson identical");
        check(r.global.processOnSolo && r.global.defaultLevelMode == 0 && r.global.lookahead == 4096, "globals round trip");
        GroupsModel bad; check(!GroupsModel::fromJson("{\"clips\":[]}", bad) && !GroupsModel::fromJson("{\"format\":\"x\"}", bad) && !GroupsModel::fromJson("nope", bad), "fromJson rejects text without the format");
        std::string j2 = "{\"format\":\"auto-malign-groups\",\"version\":1,\"nextGroup\":1,\"groups\":[{\"id\":7,\"name\":\"g\",\"levelMode\":1,\"correct\":true}],\"clips\":[],\"nodes\":[]}";
        GroupsModel r2; GroupsModel::fromJson(j2, r2);
        check(r2.nextGroup >= 8, "nextGroup restored >= max id + 1");
    }

    // 6. applyTo
    {
        GroupsModel m;
        m.clip("k0", "Lead [lead]"); m.clip("k1", "Dbl [double]"); m.clip("k2", "Beat [beat]"); m.clip("k3", "Other");
        const int g1 = m.groups[0].id; const int g2 = m.addGroup("Off"); m.group(g2)->correct = false; m.group(g2)->levelMode = 0;
        m.findClip("k1")->ref = "k0"; m.findClip("k3")->group = g2;
        ProjectState s; s.tracks.resize(4);
        m.applyTo(s, { "k0", "k1", "k2", "k3" });
        check(s.explicitGroups && s.groups.size() == 2 && s.groups[0].id == g1 && s.groups[0].levelMode == 1 && s.groups[1].levelMode == -1, "explicitGroups, groups copied, correct=false -> levelMode -1");
        check(s.tracks[0].role == TrackState::Lead && s.tracks[1].role == TrackState::Double && s.tracks[2].role == TrackState::Beat, "roles applied");
        check(s.tracks[0].group == g1 && s.tracks[1].group == g1 && s.tracks[2].group == -1 && s.tracks[3].group == g2, "group ids applied");
        check(s.tracks[1].ref == 0, "Double ref -> track index of the ref key (same group)");
        check(!s.tracks[3].correct && s.tracks[0].correct, "clip in a group with correct=false -> TrackState.correct false");
        m.findClip("k1")->group = g2;   // direct edit: a ref across groups must resolve to -1
        m.applyTo(s, { "k0", "k1", "k2", "k3" });
        check(s.tracks[1].ref == -1, "Double ref across groups -> -1");
        m.findClip("k1")->group = g1; m.findClip("k2")->correct = false;
        m.applyTo(s, { "k0", "k1", "k2", "k3" });
        check(!s.tracks[2].correct, "clip correct=false -> TrackState.correct false");
    }

    // 7. removeGroup / setClipGroup
    {
        GroupsModel m; m.clip("a", "Lead [lead]"); m.clip("b", "Dbl [double]"); m.findClip("b")->ref = "a";
        const int g1 = m.groups[0].id;
        m.setClipGroup("a", -1);
        check(m.findClip("a")->group == -1 && m.findClip("b")->ref.empty(), "setClipGroup moves the lead out: the double's ref is cleared");
        m.setClipGroup("a", g1); m.findClip("b")->ref = "a";
        const int g2 = m.addGroup("Other");
        m.setClipGroup("b", g2);
        check(m.findClip("b")->group == g2 && m.findClip("b")->ref.empty(), "setClipGroup clears the moved clip's own ref");
        m.setClipGroup("b", g1); m.findClip("b")->ref = "a";
        check(m.removeGroup(g1) && m.findClip("a")->group == -1 && m.findClip("b")->group == -1 && m.findClip("b")->ref.empty() && m.groups.size() == 1, "removeGroup ungroups its clips and clears refs");
        check(!m.removeGroup(99), "removeGroup of an unknown id is false");
    }

    // 8. buildGraph without a LiveSet
    {
        GroupsModel m; std::vector<AraTrack> ara = { { "k0", "Lead" }, { "k1", "Double" }, { "k2", "Beat" } };
        syncModel(m, ara, nullptr);
        auto B = buildGraph(m, ara, nullptr);
        const auto& g = B.g;
        check(!B.linked && g.mainNode() >= 0 && g[g.mainNode()].level == NodeLevel::L3, "Main is the L3 node");
        int l2 = 0; bool inputs = true;
        for (size_t i = 0; i < ara.size(); ++i) { int n = g.nodeForTrack(NodeLevel::L2, (int)i); if (n >= 0) ++l2; inputs &= n >= 0 && g[n].input == B.clipNode[i] && B.clipNode[i] >= 0; }
        check(l2 == 3 && inputs, "one L2 per ARA track, input = its clip node");
        check(B.l1.size() == 1 + 2 + 1 + 1 && B.l1[0].kind == "l1group" && B.l1[1].kind == "clip" && B.l1[1].group == m.groups[0].id && B.l1[1].depth == 1, "l1 rows: group row then its clips");
        check(B.l1[3].kind == "header" && B.l1[3].node == -1 && B.l1[4].kind == "clip" && B.l1[4].group == -1 && B.l1[4].key == "k2", "ungrouped clip sits under a header row");
        check(B.l2.size() == 4 && B.l2[0].kind == "main" && B.l2[1].kind == "audio" && B.l2[1].ara == 0, "l2 rows: Main then one per ARA track");
    }

    // 9. buildGraph with a LiveSet
    {
        LiveSet L;
        L.nodes = { lnode("t0", "G", "group", 0, "main", { "t1", "t2" }), lnode("t1", "Lead", "audio", 1, "t0"), lnode("t2", "Double", "audio", 2, "t0"),
                    lnode("t3", "Beat", "audio", 3, "main"), lnode("t4", "Loose", "audio", 4, ""), lnode("r0", "A-Return A", "return", 0, "main", { "t0", "t1", "t2", "t3" }),
                    lnode("main", "Main", "main", 0, "", { "t0", "t3", "r0" }) };
        L.nodes[5].nc = 1;
        std::vector<AraTrack> ara = { { "k0", "Lead", "2-Lead", 1 * 65536 }, { "k1", "Double", "3-Double", 2 * 65536 }, { "k2", "Beat", "4-Beat", 3 * 65536 } };
        GroupsModel m; syncModel(m, ara, &L);
        m.findNode("live:audio:Lead")->ref = "live:audio:Beat";     // allowed
        m.findNode("live:group:G")->ref = "live:audio:Lead";        // a bus on its own member: redundant, dropped
        m.findNode("live:audio:Double")->ref = "live:group:G";      // a track on its own group bus: a loop
        m.findClip("k1")->ref = "k0";
        auto B = buildGraph(m, ara, &L); const auto& g = B.g;
        check(B.linked, "linked with the Live routing");
        const int nG = B.nodeOf("live:group:G"), nL = B.nodeOf("live:audio:Lead"), nD = B.nodeOf("live:audio:Double"), nB = B.nodeOf("live:audio:Beat"), nR = B.nodeOf("live:return:A-Return A");
        check(nG >= 0 && nL >= 0 && nD >= 0 && nB >= 0 && nR >= 0 && g[nL].parent == nG && g[nD].parent == nG && g[nB].parent == g.mainNode(), "Live nodes nested as in the set");
        check(g[nL].input == B.clipNode[0] && g[nD].input == B.clipNode[1] && g[nB].input == B.clipNode[2], "ARA tracks map to Live tracks via sequenceTrack");
        check(g[nL].set.repair && !g[g.mainNode()].set.repair, "node settings applied from the model (track repair on, main off)");
        bool all = true; for (int t : { nL, nB }) all &= has(B.refChoices(nR), t);
        check(all, "a return may reference a track that sends to it (no loop)");
        check(!has(B.refChoices(nL), nR), "a track may not reference a return it feeds (loop)");
        check(!has(B.refChoices(nL), nG), "a track may not reference its own group bus");
        check(!has(B.refChoices(nG), nL), "a group bus may not reference its own child");
        check(has(B.refChoices(nL), nB), "Lead may reference Beat");
        const int cD = B.clipNode[1];
        auto rc = B.refChoices(cD);
        check(rc.size() == 1 && rc[0] == B.clipNode[0], "an L1 Double's refChoices list only clips of the same group");
        check(g[cD].ref == B.clipNode[0], "the double's stored clip ref applied");
        const auto* rr = rowOf(B.l2, "live:return:A-Return A");
        check(rr && rr->nc == 1 && rr->kind == "return", "nc copied into the return's row");
        const auto* rl = rowOf(B.l2, "live:audio:Lead");
        check(rl && rl->ara == 0 && rl->depth == 2 && rl->note.find("clip: Lead") != std::string::npos, "Lead row: ara index, depth, note");
        const auto* rx = rowOf(B.l2, "live:audio:Loose");
        check(rx && rx->note.find("not on Main") != std::string::npos, "a track not on Main is listed");
        check(g[nL].ref == nB, "stored node ref (Lead -> Beat) applied");
        check(g[nG].ref != nL, "redundant stored ref (G -> its own member Lead) dropped");
        check(g[nD].ref != nG, "looping stored ref (Double -> its own group G) dropped");
    }

    // 10. studio: SessionGraph::fromProject
    {
        ProjectState s; s.tracks.resize(4);
        s.tracks[0].name = "a"; s.tracks[0].role = TrackState::Lead; s.tracks[1].name = "b"; s.tracks[1].role = TrackState::Double;
        s.tracks[2].name = "c"; s.tracks[2].role = TrackState::Other; s.tracks[3].name = "d"; s.tracks[3].role = TrackState::Beat;
        {
            auto g = SessionGraph::fromProject(s);
            check(g.l1Groups().size() == 1 && g[g.l1Groups()[0]].name == "Vocal group" && g.l1Tracks(g.l1Groups()[0]).size() == 3, "without explicitGroups: one 'Vocal group' of the vocal roles (unchanged)");
        }
        s.explicitGroups = true; s.groups = { { 1, "A", 1 }, { 2, "B", 0 } };
        s.tracks[0].group = 1; s.tracks[1].group = 1; s.tracks[2].group = 2; s.tracks[3].group = -1;
        auto g = SessionGraph::fromProject(s);
        auto gs = g.l1Groups();
        check(gs.size() == 2 && g[gs[0]].name == "A" && g[gs[1]].name == "B", "explicitGroups: two groups");
        check(g[gs[0]].set.levelMode == 1 && g[gs[1]].set.levelMode == 0, "each group keeps its own levelMode");
        check(g.l1Tracks(gs[0]).size() == 2 && g.l1Tracks(gs[1]).size() == 1, "members follow the group ids");
    }

    // 4.4 test hook: edits by name
    {
        GroupsModel m; m.clip("src:1", "Lead"); m.clip("src:2", "Dbl L"); m.clip("src:3", "Dbl R"); m.clip("src:4", "Beat");
        m.node("audio", "Lead", "t0"); m.node("return", "A-Return A", "r0");
        am::studio::Json ops; am::studio::parseJson(R"({"ops":[
            {"op":"role","clip":"Lead","role":"Lead"},{"op":"role","clip":"Dbl L","role":"Double"},{"op":"role","clip":"Dbl R","role":"Double"},
            {"op":"lead","clip":"Dbl R","lead":"Lead"},{"op":"group.rename","from":"Vocal group","to":"Vocals"},{"op":"group.new","name":"Beat"},
            {"op":"role","clip":"Beat","role":"Beat"},{"op":"clip.group","clip":"Beat","group":"Beat"},{"op":"group.level","group":"Beat","level":"own"},
            {"op":"node.ref","node":"Return A","ref":"Lead"},{"op":"solo_process","on":true},{"op":"role","clip":"Nope","role":"Lead"},{"op":"lead","clip":"Dbl L","lead":"Beat"}]})", ops);
        std::string log; bool clips = false;
        const int f = applyTestOps(m, *ops.get("ops"), log, clips);
        check(f == 2 && clips, "test ops: 2 expected failures (unknown clip, lead in another group)");
        check(m.findClip("src:3")->ref == "src:1" && m.findClip("src:2")->ref.empty(), "test ops: picked lead set, auto lead kept");
        check(m.groups.size() == 2 && m.groups[0].name == "Vocals" && m.groups[1].levelMode == 0 && m.findClip("src:4")->group == m.groups[1].id, "test ops: rename, new group, clip.group, level");
        check(m.findNode("live:return:A-Return A")->ref == "live:audio:Lead" && m.global.processOnSolo, "test ops: node.ref by plain return name, solo_process");
    }

    // 4.4 Live round 1 fixes: return-to-return refs, a Lead on its auto-following Double
    {
        LiveSet L;
        L.nodes = { lnode("t0", "Lead", "audio", 0, "main"), lnode("t1", "Dbl", "audio", 1, "main"), lnode("t2", "Dbl2", "audio", 2, "main"),
                    lnode("r0", "A-Return A", "return", 0, "main", { "t0", "t1", "t2" }), lnode("r1", "B-Return B", "return", 1, "main", { "t0", "t1", "t2" }),
                    lnode("main", "Main", "main", 0, "", { "t0", "t1", "t2", "r0", "r1" }) };
        std::vector<AraTrack> ara = { { "k0", "Lead", "Lead", 0 }, { "k1", "Dbl", "Dbl", 65536 }, { "k2", "Dbl2", "Dbl2", 2 * 65536 } };
        GroupsModel m; syncModel(m, ara, &L);
        m.findClip("k0")->role = TrackState::Lead; m.findClip("k1")->role = TrackState::Double; m.findClip("k2")->role = TrackState::Double; m.findClip("k2")->ref = "k0";
        auto B = buildGraph(m, ara, &L);
        const int nA = B.nodeOf("live:return:A-Return A"), nBr = B.nodeOf("live:return:B-Return B"), nL = B.nodeOf("live:audio:Lead");
        auto cA = B.refChoices(nA);
        check(!has(cA, nBr) && has(cA, nL) && !has(B.refChoices(nBr), nA), "a return never offers another return; a track still");
        auto cl = B.refChoices(B.clipNode[0]);
        check(!has(cl, B.clipNode[1]) && !has(cl, B.clipNode[2]), "a Lead offers neither its auto Double nor its picked Double (both follow it)");
        auto cl2 = B.refChoices(B.clipNode[1]);
        check(has(cl2, B.clipNode[0]), "the auto Double still offers the Lead");
    }

    std::printf("%s\n", fails ? "FAILED" : "all passed");
    return fails ? 1 : 0;
}
