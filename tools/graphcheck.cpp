// graphcheck: the phase-4 L/R repair pre-process on a folder of stems, as the L2 nodes run it (30 deg, fold below 120 Hz,
// silence gate). Prints each source's whole-song mono loss before -> after, then the mix three ways: untouched,
// master-only repair, per-source repair (+ master). Usage: graphcheck <folder of WAVs> [--nogate]
#include "am/studio/graph.h"
#include <cstdio>
#include <filesystem>
using namespace am::studio;

int main(int argc, char** argv) {
    if (argc < 2) { std::fprintf(stderr, "usage: graphcheck <folder of WAVs>\n"); return 2; }
    std::vector<std::string> files; for (auto& e : std::filesystem::directory_iterator(argv[1])) if (e.path().extension() == ".wav") files.push_back(e.path().string());
    std::sort(files.begin(), files.end()); if (files.empty()) { std::fprintf(stderr, "no WAV files\n"); return 1; }
    const bool ng = argc > 2 && std::string(argv[2]) == "--nogate"; auto rep = [&](const Stereo& x, int r) { return repairNode(x, r, ng); };
    Stereo mix, perSource; int sr = 0;
    std::printf("mono loss (dB, 0 = mono-safe, -3 = uncorrelated)%s\n", ng ? ", no silence gate" : "");
    for (auto& f : files) {
        Stereo x; WavInfo wi; if (!readWav(f, x, wi)) { std::fprintf(stderr, "skip %s: %s\n", f.c_str(), wi.error.c_str()); continue; }
        if (!sr) sr = wi.sampleRate;
        const Stereo y = rep(x, sr);
        std::printf("  %-48s %7.2f -> %7.2f\n", std::filesystem::path(f).stem().string().c_str(), twotrack::detail::wholeMonoLossDb(x), twotrack::detail::wholeMonoLossDb(y));
        mix.add(x); perSource.add(y);
    }
    const Stereo master = rep(mix, sr), both = rep(perSource, sr);
    std::printf("  mix: untouched %.2f, master-only repair %.2f, per-source %.2f, per-source + master %.2f\n",
                twotrack::detail::wholeMonoLossDb(mix), twotrack::detail::wholeMonoLossDb(master), twotrack::detail::wholeMonoLossDb(perSource), twotrack::detail::wholeMonoLossDb(both));
    return 0;
}
