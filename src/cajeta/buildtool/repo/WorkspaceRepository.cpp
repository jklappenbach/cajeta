#include "cajeta/buildtool/repo/WorkspaceRepository.h"

#include "cajeta/buildtool/OutputLayout.h"

#include <filesystem>
#include <fstream>
#include <sstream>

namespace cajeta::buildtool {

    namespace {

        namespace fs = std::filesystem;

        // Where `m`'s build action puts its library archive.
        llvm::Expected<fs::path> archiveOf(const WorkspaceMember& m) {
            auto layout = resolveOutputLayout(&m.manifest);
            if (!layout) return layout.takeError();
            auto at = resolveArtifactLocation(*layout, "archived-ir",
                                              m.manifest.details.name,
                                              m.manifest.details.version);
            if (!at) return at.takeError();
            return at->path.is_absolute() ? at->path : fs::path(m.absPath) / at->path;
        }

    } // namespace

    WorkspaceRepository::WorkspaceRepository(Workspace ws) : ws_(std::move(ws)) {}

    llvm::Expected<RepositoryPtr> WorkspaceRepository::enclosing(
            const std::string& projectRoot) {
        auto root = discoverWorkspaceRoot(projectRoot);
        if (!root) return RepositoryPtr{};
        auto ws = loadWorkspace(*root);
        if (!ws) return ws.takeError();
        std::error_code ec;
        for (const auto& m : ws->members) {
            if (fs::equivalent(m.absPath, projectRoot, ec)) {
                return std::make_shared<WorkspaceRepository>(std::move(*ws));
            }
        }
        return RepositoryPtr{};
    }

    const WorkspaceMember* WorkspaceRepository::member(
            const std::string& packageName) const {
        for (const auto& m : ws_.members) {
            if (m.manifest.details.name == packageName) return &m;
        }
        return nullptr;
    }

    llvm::Expected<std::vector<std::string>> WorkspaceRepository::listVersions(
            const std::string& packageName) const {
        std::vector<std::string> out;
        if (const auto* m = member(packageName)) {
            auto archive = archiveOf(*m);
            if (!archive) return archive.takeError();
            std::error_code ec;
            if (fs::is_regular_file(*archive, ec)) out.push_back(m->manifest.details.version);
        }
        return out;
    }

    llvm::Expected<std::string> WorkspaceRepository::fetch(
            const std::string& packageName, const std::string& version) const {
        const auto* m = member(packageName);
        if (!m || m->manifest.details.version != version) {
            return llvm::createStringError(llvm::inconvertibleErrorCode(),
                "workspace: no member provides '" + packageName + "' at " + version);
        }
        auto archive = archiveOf(*m);
        if (!archive) return archive.takeError();
        return archive->string();
    }

    llvm::Expected<std::optional<std::string>> WorkspaceRepository::fetchManifestJson(
            const std::string& packageName, const std::string& version) const {
        const auto* m = member(packageName);
        if (!m || m->manifest.details.version != version) return std::optional<std::string>{};
        std::ifstream in(m->manifestPath, std::ios::binary);
        std::ostringstream bytes;
        bytes << in.rdbuf();
        return std::optional<std::string>{bytes.str()};
    }

} // namespace cajeta::buildtool
