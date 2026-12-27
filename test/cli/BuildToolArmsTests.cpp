// The `cajeta` buildtool verbs beyond build/run/init: workspace, toolchain,
// install, upgrade, publish, verify-reproducible, and the coverage
// dispatcher's own arms. BuildToolCommands.cpp is the battery's single
// largest coverage gap (1,390 uncovered lines) because these commands had
// no consumer at all.
//
// Everything runs hermetically in a temp world: HOME, XDG_*, OLLA_HOME and
// CAJETA_TOOLCHAIN_HOME all point inside it, so the toolchain store, the
// Olla store and the trust store are per-test and disposable. No network:
// `toolchain install` is layout-only by design (v1), `install <archive>`
// reads a local .cja, and `publish` is driven only to its argument-
// validation arms.

#include <gtest/gtest.h>
#include "cajeta/compile/CajetaArchive.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include "../PortableEnv.h"

namespace fs = std::filesystem;
using cajeta::CajetaArchive;
using cajeta::CajetaArchiveEntry;

namespace {

std::string compilerBinary() {
    const char* envRoot = std::getenv("CAJETA_SOURCE_ROOT");
    std::string r;
    if (envRoot && *envRoot) r = envRoot;
    else {
#ifdef CAJETA_SOURCE_ROOT_DEFAULT
        r = CAJETA_SOURCE_ROOT_DEFAULT;
#else
        r = ".";
#endif
    }
    return r + "/build/src/cajeta";
}

int exitCodeOf(int systemStatus) {
#ifdef _WIN32
    return systemStatus;
#else
    return WIFEXITED(systemStatus) ? WEXITSTATUS(systemStatus) : -1;
#endif
}

struct ArmWorld {
    fs::path root;
    ArmWorld() {
        static std::mt19937_64 rng(std::random_device{}());
        root = fs::temp_directory_path()
             / ("cajeta_arms_" + std::to_string(rng()));
        fs::create_directories(root / "home");
        fs::create_directories(root / "work");
    }
    ~ArmWorld() {
        std::error_code ec;
        fs::remove_all(root, ec);
    }

    fs::path outLog() const { return root / "out.log"; }
    fs::path ollaHome() const { return root / "olla"; }
    fs::path toolchainHome() const { return root / "toolchains"; }
    fs::path workDir() const { return root / "work"; }

    int runIn(const fs::path& dir, const std::string& args) {
        std::string cmd = CAJETA_PORTABLE_CD + dir.string()
            + " && " + cajeta_env_prefix({
                  {"HOME", (root / "home").string()},
                  {"XDG_CONFIG_HOME", (root / "home" / ".config").string()},
                  {"XDG_DATA_HOME", (root / "home" / ".local").string()},
                  {"OLLA_HOME", ollaHome().string()},
                  {"CAJETA_TOOLCHAIN_HOME", toolchainHome().string()}})
            + compilerBinary() + " " + args
            + " > " + outLog().string() + " 2>&1";
        return exitCodeOf(std::system(cajeta_shell(cmd).c_str()));
    }
    int run(const std::string& args) { return runIn(workDir(), args); }

    std::string output() const {
        std::ifstream in(outLog());
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    // `cajeta init <template> <dir>` — the fixture project generator.
    fs::path initProject(const std::string& tmpl, const std::string& name) {
        fs::path dir = root / name;
        fs::create_directories(dir);
        EXPECT_EQ(run("init " + tmpl + " " + dir.string()), 0) << output();
        return dir;
    }

    std::string manifestOf(const fs::path& dir) const {
        std::ifstream in(dir / "cajeta.json");
        std::stringstream ss;
        ss << in.rdbuf();
        return ss.str();
    }

    // `cajeta coverage ignore` edits `plugins.cajeta.coverage`, so the plugin
    // must be DECLARED first. The basic archetype no longer ships that
    // declaration — declaring an unpublished plugin made `cajeta init basic
    // && cajeta build` fail — so a coverage test states its own precondition.
    void declareCoveragePlugin(const fs::path& dir) const {
        std::string m = manifestOf(dir);
        size_t brace = m.find('{');
        ASSERT_NE(brace, std::string::npos) << "manifest has no object";
        m.insert(brace + 1,
                 "\n    \"plugins\": { \"cajeta.coverage\": \"1.0.*\" },\n");
        std::ofstream(dir / "cajeta.json") << m;
    }

    // A minimal library .cja (no entry-method) for `cajeta install`.
    fs::path writeLibraryArchive(const std::string& file,
                                 const std::string& name = "com.example.lib",
                                 const std::string& version = "1.0.0") {
        CajetaArchive arc(name, version, CajetaArchive::Kind::Cja);
        CajetaArchiveEntry src;
        src.name = "com/example/L.cajeta";
        src.kindTag = CajetaArchive::EntryKind::ClassSource;
        std::string body = "package com.example;\npublic class L {}\n";
        src.data.assign(body.begin(), body.end());
        arc.addEntry(std::move(src));
        fs::path p = root / file;
        arc.writeTo(p.string());
        return p;
    }
};

} // namespace

// ─── workspace ─────────────────────────────────────────────────────

TEST(BuildToolArmsTests, workspaceUsageHelpAndUnknownSubcommand) {
    ArmWorld w;
    EXPECT_EQ(w.run("workspace"), 1);
    EXPECT_NE(w.output().find("Usage: cajeta workspace"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("workspace --help"), 0);
    EXPECT_NE(w.output().find("members"), std::string::npos) << w.output();

    EXPECT_EQ(w.run("workspace frobnicate"), 1);
    EXPECT_NE(w.output().find("unknown subcommand 'frobnicate'"),
              std::string::npos) << w.output();
}

TEST(BuildToolArmsTests, workspaceMembersListsTheWorkspace) {
    ArmWorld w;
    fs::path ws = w.initProject("workspace", "ws");

    // From the workspace root: discovery walks ancestors from cwd.
    EXPECT_EQ(w.runIn(ws, "workspace members"), 0) << w.output();
    std::string out = w.output();
    EXPECT_NE(out.find("Workspace root:"), std::string::npos) << out;

    // Explicit --manifest= skips discovery and names the same root.
    EXPECT_EQ(w.runIn(w.workDir(),
        "workspace members --manifest=" + (ws / "cajeta.json").string()), 0)
        << w.output();
    EXPECT_NE(w.output().find("Workspace root:"), std::string::npos)
        << w.output();
}

TEST(BuildToolArmsTests, workspaceMembersOutsideAWorkspaceFails) {
    ArmWorld w;
    EXPECT_EQ(w.run("workspace members"), 1);
    EXPECT_NE(w.output().find("no workspace root found"), std::string::npos)
        << w.output();
}

TEST(BuildToolArmsTests, workspaceTaskArgumentArms) {
    ArmWorld w;
    // Unknown argument is refused before any workspace resolution.
    EXPECT_EQ(w.run("workspace build --bogus"), 1);
    EXPECT_NE(w.output().find("unknown argument"), std::string::npos)
        << w.output();

    // A bad --diag-format is its own refusal.
    EXPECT_EQ(w.run("workspace build --diag-format=xml"), 1);
    EXPECT_NE(w.output().find("diag-format"), std::string::npos)
        << w.output();

    // No workspace in scope: build/publish/test all report it.
    EXPECT_EQ(w.run("workspace publish"), 1);
    EXPECT_NE(w.output().find("no workspace root found"), std::string::npos)
        << w.output();
    EXPECT_EQ(w.run("workspace test"), 1);
    EXPECT_NE(w.output().find("no workspace root found"), std::string::npos)
        << w.output();
}

namespace {

// A workspace of a library `geom` and a program `app` that depends on it, both with default layouts.
fs::path siblingWorkspace(const ArmWorld& w, const std::string& answer = "41") {
    fs::path ws = w.root / "pair";
    auto put = [](const fs::path& p, const std::string& text) {
        fs::create_directories(p.parent_path());
        std::ofstream(p, std::ios::binary) << text;
    };
    put(ws / "cajeta.json",
        "{ \"details\": { \"name\": \"pair.root\", \"version\": \"1.0.0\" },\n"
        "  \"workspace\": { \"members\": [\"app\", \"geom\"] } }\n");
    const std::string tasks = "\"tasks\": { \"build\": { \"actions\": ["
        "{ \"action\": \"build\", \"flavor\": \"debug\", \"id\": \"art\" }] } }";
    put(ws / "geom" / "cajeta.json",
        "{ \"details\": { \"name\": \"pair.geom\", \"version\": \"0.1.0\" },\n  " + tasks + " }\n");
    put(ws / "geom/src/main/cajeta/pair/geom/Area.cajeta",
        "package pair.geom;\npublic class Area {\n    public static int32 of() { return " + answer + "; }\n}\n");
    put(ws / "app" / "cajeta.json",
        "{ \"details\": { \"name\": \"pair.app\", \"version\": \"0.1.0\" },\n"
        "  \"settings\": { \"dependencies\": { \"pair.geom\": \"0.1.0\" },\n"
        "    \"build\": { \"entry-method\": \"pair.app.Main.run\" } },\n  " + tasks + " }\n");
    put(ws / "app/src/main/cajeta/pair/app/Main.cajeta",
        "package pair.app;\nimport pair.geom.Area;\npublic class Main {\n"
        "    public static int32 run() { return Area.of() + 1; }\n}\n");
    return ws;
}

int runApp(const fs::path& ws) {
    fs::path exe = ws / "app/build/exe/pair.app";
    if (!fs::exists(exe)) exe += ".exe";
    return exitCodeOf(std::system(exe.string().c_str()));
}

} // namespace

// Reported 2026-12-26: a member's build ran in the workspace root, and a sibling was looked for in ~/.olla only.
TEST(BuildToolArmsTests, workspaceBuildRunsEachMemberInItsDirectoryAndFindsSiblings) {
    ArmWorld w;
    fs::path ws = siblingWorkspace(w);
    ASSERT_EQ(w.runIn(ws, "workspace build"), 0) << w.output();
    EXPECT_TRUE(fs::exists(ws / "geom/build/archive/pair.geom-0.1.0.cja"));
    EXPECT_FALSE(fs::exists(ws / "build")) << "a member's output landed in the workspace root";
    EXPECT_EQ(runApp(ws), 42);
    // An unpublished sibling stays out of the user's store.
    EXPECT_FALSE(fs::exists(w.ollaHome() / "pair.geom"));

    // The same version rebuilt with other code is what the next build links.
    siblingWorkspace(w, "6");
    ASSERT_EQ(w.runIn(ws / "app", "workspace build"), 0) << w.output();
    EXPECT_EQ(runApp(ws), 7);

    // One member by name, and a plain build inside it, find the built sibling too.
    EXPECT_EQ(w.runIn(ws, "app:build"), 0) << w.output();
    EXPECT_EQ(w.runIn(ws / "app", "build"), 0) << w.output();
}

TEST(BuildToolArmsTests, aSiblingNotYetBuiltIsNamedAsTried) {
    ArmWorld w;
    fs::path ws = siblingWorkspace(w);
    EXPECT_NE(w.runIn(ws / "app", "build"), 0);
    EXPECT_NE(w.output().find("tried: workspace, olla"), std::string::npos) << w.output();
}

// ─── flavors ───────────────────────────────────────────────────────

namespace {

// Builds a program that reads one element past an array with `flavor`, runs it, and answers what it printed.
std::string readPastTheEnd(ArmWorld& w, const std::string& name, const std::string& flavor, int& exit) {
    fs::path dir = w.root / name;
    fs::create_directories(dir / "src/main/cajeta/past");
    std::ofstream(dir / "cajeta.json", std::ios::binary)
        << "{ \"details\": { \"name\": \"past.end\", \"version\": \"0.1.0\" },\n"
           "  \"settings\": { \"build\": { \"entry-method\": \"past.Main.run\" } },\n"
           "  \"tasks\": { \"build\": { \"actions\": [ { \"action\": \"build\", \"flavor\": "
        << flavor << ", \"id\": \"art\" } ] } } }\n";
    std::ofstream(dir / "src/main/cajeta/past/Main.cajeta", std::ios::binary)
        << "package past;\npublic class Main {\n"
           "    @NoInline static int32 at(int32[] a, int64 i) { return a[i]; }\n"
           "    public static int32 run() {\n"
           "        int32[] a = heap int32[4];\n"
           "        int32 got = Main.at(a, a.count());\n"
           "        System.stdout.println(\"read past the end\");\n"
           "        return got - got;\n    }\n}\n";
    EXPECT_EQ(w.runIn(dir, "build"), 0) << w.output();
    fs::path exe = dir / "build/exe/past.end";
    if (!fs::exists(exe)) exe += ".exe";
    exit = std::system(cajeta_shell(exe.string() + " > " + w.outLog().string() + " 2>&1").c_str());
    return w.output();
}

} // namespace

// open-defects D-22: a release build used to drop the checks, so a bad index went on silently.
TEST(BuildToolArmsTests, aReleaseBuildStopsAtAnIndexPastTheEnd) {
    ArmWorld w;
    int exit = 0;
    std::string said = readPastTheEnd(w, "kept", "\"release\"", exit);
    EXPECT_NE(exit, 0);
    EXPECT_NE(said.find("array index 4 out of bounds for dimension size 4"), std::string::npos) << said;
    EXPECT_EQ(said.find("read past the end"), std::string::npos) << said;
}

TEST(BuildToolArmsTests, aProjectCanTurnItsReleaseChecksOff) {
    ArmWorld w;
    int exit = 0;
    std::string said = readPastTheEnd(w, "dropped", "{ \"base\": \"release\", \"bounds-check\": \"off\" }", exit);
    EXPECT_EQ(exit, 0);
    EXPECT_NE(said.find("read past the end"), std::string::npos) << said;
}

// ─── toolchain ─────────────────────────────────────────────────────

TEST(BuildToolArmsTests, toolchainUsageHelpAndUnknownSubcommand) {
    ArmWorld w;
    EXPECT_EQ(w.run("toolchain"), 1);
    EXPECT_NE(w.output().find("Usage: cajeta toolchain"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("toolchain --help"), 0);
    EXPECT_NE(w.output().find("install <dist>:<ver>"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("toolchain frobnicate"), 1);
    EXPECT_NE(w.output().find("unknown subcommand"), std::string::npos)
        << w.output();
}

// v1 install is layout-only: it claims the install root and lays the
// bin/lib/share skeleton the dispatcher consults. `list` then sees it.
TEST(BuildToolArmsTests, toolchainInstallLaysSkeletonAndListSeesIt) {
    ArmWorld w;
    EXPECT_EQ(w.run("toolchain install acme:1.2.3"), 0) << w.output();
    EXPECT_NE(w.output().find("Installed (skeleton) acme:1.2.3"),
              std::string::npos) << w.output();

    fs::path installRoot = w.toolchainHome() / "acme" / "1.2.3";
    bool laid = fs::exists(installRoot / "bin")
             && fs::exists(installRoot / "lib")
             && fs::exists(installRoot / "share");
    EXPECT_TRUE(laid) << w.output();

    EXPECT_EQ(w.run("toolchain list"), 0) << w.output();
    EXPECT_NE(w.output().find("acme"), std::string::npos) << w.output();
    EXPECT_NE(w.output().find("1.2.3"), std::string::npos) << w.output();
}

TEST(BuildToolArmsTests, toolchainInstallRejectsMalformedArgument) {
    ArmWorld w;
    EXPECT_EQ(w.run("toolchain install"), 1);
    EXPECT_NE(w.output().find("Usage: cajeta toolchain install"),
              std::string::npos) << w.output();

    EXPECT_EQ(w.run("toolchain install acme"), 1);          // no colon
    EXPECT_NE(w.output().find("<distribution>:<version>"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("toolchain install :1.0"), 1);          // empty dist
    EXPECT_EQ(w.run("toolchain install acme:"), 1);         // empty version
}

TEST(BuildToolArmsTests, toolchainRemoveInstalledAndMissing) {
    ArmWorld w;
    ASSERT_EQ(w.run("toolchain install acme:2.0.0"), 0) << w.output();

    EXPECT_EQ(w.run("toolchain remove acme:2.0.0"), 0) << w.output();
    EXPECT_NE(w.output().find("Removed acme:2.0.0"), std::string::npos)
        << w.output();
    EXPECT_FALSE(fs::exists(w.toolchainHome() / "acme" / "2.0.0"));

    // Second removal: not installed.
    EXPECT_EQ(w.run("toolchain remove acme:2.0.0"), 1);
    EXPECT_NE(w.output().find("is not installed"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("toolchain remove nonsense"), 1);       // malformed
}

TEST(BuildToolArmsTests, toolchainDefaultRequiresAnInstallThenSymlinks) {
    ArmWorld w;
    // Not installed → refusal that names the install command.
    EXPECT_EQ(w.run("toolchain default acme:3.0.0"), 1);
    EXPECT_NE(w.output().find("is not installed"), std::string::npos)
        << w.output();

    ASSERT_EQ(w.run("toolchain install acme:3.0.0"), 0) << w.output();
    EXPECT_EQ(w.run("toolchain default acme:3.0.0"), 0) << w.output();
    EXPECT_NE(w.output().find("Default is now acme:3.0.0"),
              std::string::npos) << w.output();

    // Re-pointing the default is idempotent (remove + recreate).
    ASSERT_EQ(w.run("toolchain install acme:3.1.0"), 0) << w.output();
    EXPECT_EQ(w.run("toolchain default acme:3.1.0"), 0) << w.output();

    EXPECT_EQ(w.run("toolchain default"), 1);               // usage
    EXPECT_EQ(w.run("toolchain default garbage"), 1);       // malformed
}

TEST(BuildToolArmsTests, toolchainPinWritesSettingsToolchain) {
    ArmWorld w;
    fs::path proj = w.initProject("basic", "pinproj");

    EXPECT_EQ(w.runIn(proj, "toolchain pin 0.19.0"), 0) << w.output();
    std::string m = w.manifestOf(proj);
    EXPECT_NE(m.find("toolchain"), std::string::npos) << m;
    EXPECT_NE(m.find("0.19.0"), std::string::npos) << m;

    // Re-pinning overwrites rather than appending a second block.
    EXPECT_EQ(w.runIn(proj, "toolchain pin 0.19.1"), 0) << w.output();
    m = w.manifestOf(proj);
    EXPECT_NE(m.find("0.19.1"), std::string::npos) << m;

    // Explicit --manifest= form, and the missing-manifest refusal.
    EXPECT_EQ(w.runIn(w.workDir(),
        "toolchain pin 0.19.2 --manifest=" + (proj / "cajeta.json").string()),
        0) << w.output();
    EXPECT_EQ(w.run("toolchain pin 0.19.0"), 1);            // no manifest here
    EXPECT_NE(w.output().find("cannot read"), std::string::npos)
        << w.output();
    EXPECT_EQ(w.run("toolchain pin"), 1);                   // usage
}

TEST(BuildToolArmsTests, toolchainWhichAndShowReport) {
    ArmWorld w;
    EXPECT_EQ(w.run("toolchain which"), 0) << w.output();
    EXPECT_FALSE(w.output().empty()) << "which printed nothing";

    EXPECT_EQ(w.run("toolchain show"), 0) << w.output();
    EXPECT_NE(w.output().find("Dispatch"), std::string::npos) << w.output();
}

// ─── install ───────────────────────────────────────────────────────




// Project mode (`cajeta install` with no archive) installs the cwd LIBRARY
// into ~/.olla — a project that declares an entry-method builds an
// executable and is refused before anything is built.
TEST(BuildToolArmsTests, installProjectModeRefusesAnExecutableProject) {
    ArmWorld w;
    fs::path proj = w.initProject("basic", "exeproj");
    EXPECT_EQ(w.runIn(proj, "install"), 1);
    EXPECT_NE(w.output().find("only libraries can be installed"),
              std::string::npos) << w.output();
}

TEST(BuildToolArmsTests, installProjectModeNeedsAManifest) {
    ArmWorld w;
    EXPECT_EQ(w.run("install"), 1);
    EXPECT_FALSE(w.output().empty()) << "expected a diagnostic";
}

// ─── upgrade ───────────────────────────────────────────────────────

TEST(BuildToolArmsTests, upgradeHelpAndArgumentArms) {
    ArmWorld w;
    EXPECT_EQ(w.run("upgrade --help"), 0);
    EXPECT_NE(w.output().find("Usage: cajeta upgrade"), std::string::npos)
        << w.output();
    EXPECT_NE(w.output().find("--melt"), std::string::npos) << w.output();

    EXPECT_EQ(w.run("upgrade --bogus"), 1);
    EXPECT_NE(w.output().find("unknown argument"), std::string::npos)
        << w.output();

    fs::path proj = w.initProject("basic", "upproj");
    EXPECT_EQ(w.runIn(proj, "upgrade name@"), 1);          // malformed spec
    EXPECT_NE(w.output().find("malformed"), std::string::npos) << w.output();
    EXPECT_EQ(w.runIn(proj, "upgrade @1.0.0"), 1);
}

TEST(BuildToolArmsTests, upgradeDryRunLeavesTheManifestAlone) {
    ArmWorld w;
    fs::path proj = w.initProject("basic", "dryproj");
    ASSERT_EQ(w.runIn(proj, "add com.example.dep@1.0.0"), 0) << w.output();
    std::string before = w.manifestOf(proj);

    // Offline: the registry lookup fails, but --dry-run must never write.
    w.runIn(proj, "upgrade --dry-run --yes");
    EXPECT_EQ(w.manifestOf(proj), before) << w.output();
}

TEST(BuildToolArmsTests, upgradeMissingManifestReported) {
    ArmWorld w;
    EXPECT_NE(w.run("upgrade --manifest=/no/such/cajeta.json"), 0);
    EXPECT_FALSE(w.output().empty()) << "expected a diagnostic";
}

// ─── publish ───────────────────────────────────────────────────────

TEST(BuildToolArmsTests, publishHelpAndUrlRequirement) {
    ArmWorld w;
    EXPECT_EQ(w.run("publish --help"), 0);
    EXPECT_NE(w.output().find("Usage: cajeta publish"), std::string::npos)
        << w.output();
    EXPECT_NE(w.output().find("--url=URL"), std::string::npos) << w.output();

    EXPECT_EQ(w.run("publish"), 2);
    EXPECT_NE(w.output().find("--url is required"), std::string::npos)
        << w.output();
}

TEST(BuildToolArmsTests, publishNeedsAReadableManifest) {
    ArmWorld w;
    EXPECT_NE(w.run("publish --url=https://example.invalid "
                    "--manifest=/no/such/cajeta.json"), 0);
    EXPECT_FALSE(w.output().empty()) << "expected a diagnostic";
}

// ─── coverage dispatcher + verify-reproducible ─────────────────────

TEST(BuildToolArmsTests, coverageUsageHelpAndUnknownSubcommand) {
    ArmWorld w;
    EXPECT_EQ(w.run("coverage"), 1);
    EXPECT_NE(w.output().find("Usage: cajeta coverage"), std::string::npos)
        << w.output();

    EXPECT_EQ(w.run("coverage --help"), 0);
    EXPECT_NE(w.output().find("ignore"), std::string::npos) << w.output();

    EXPECT_EQ(w.run("coverage frobnicate"), 1);
    EXPECT_NE(w.output().find("expected: ignore, list, remove"),
              std::string::npos) << w.output();
}

TEST(BuildToolArmsTests, coverageListFiltersByKindAndRemoveTakesHelp) {
    ArmWorld w;
    fs::path proj = w.initProject("basic", "covproj");
    w.declareCoveragePlugin(proj);
    ASSERT_EQ(w.runIn(proj, "coverage ignore --kind=file "
                            "--pattern=src/Gen.cajeta --reason=generated"), 0)
        << w.output();
    ASSERT_EQ(w.runIn(proj, "coverage ignore --kind=package "
                            "--pattern=com.example.gen --reason=generated"), 0)
        << w.output();

    EXPECT_EQ(w.runIn(proj, "coverage list --kind=package"), 0) << w.output();
    std::string out = w.output();
    EXPECT_NE(out.find("com.example.gen"), std::string::npos) << out;
    EXPECT_EQ(out.find("src/Gen.cajeta"), std::string::npos) << out;

    EXPECT_EQ(w.runIn(proj, "coverage list --help"), 0);
    EXPECT_NE(w.output().find("Usage: cajeta coverage list"),
              std::string::npos) << w.output();
    EXPECT_EQ(w.runIn(proj, "coverage remove --help"), 0);
    EXPECT_NE(w.output().find("Usage: cajeta coverage remove"),
              std::string::npos) << w.output();

    EXPECT_EQ(w.runIn(proj, "coverage list --bogus"), 1);
    EXPECT_NE(w.output().find("unknown argument"), std::string::npos)
        << w.output();
}

