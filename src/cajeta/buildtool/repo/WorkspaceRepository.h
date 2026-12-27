// Cajeta build-tool workspace repository: the archives a workspace's members have
// built, offered to their siblings at the versions their manifests declare.

#pragma once

#include "cajeta/buildtool/Repository.h"
#include "cajeta/buildtool/Workspace.h"

namespace cajeta::buildtool {

    class WorkspaceRepository : public Repository {
    public:
        // The name a sibling resolves from. Such a pick is never mirrored into ~/.olla,
        // where an unpublished build would reach every other project.
        static constexpr const char* kName = "workspace";

        explicit WorkspaceRepository(Workspace ws);

        // The repository for the member at `projectRoot`, or null when no enclosing
        // workspace lists that directory.
        static llvm::Expected<RepositoryPtr> enclosing(const std::string& projectRoot);

        std::string name() const override { return kName; }
        std::string origin() const override { return ws_.rootPath; }

        // The declared version of the member named `packageName`, once its archive is built.
        llvm::Expected<std::vector<std::string>> listVersions(
            const std::string& packageName) const override;

        llvm::Expected<std::string> fetch(
            const std::string& packageName,
            const std::string& version) const override;

        llvm::Expected<std::optional<std::string>> fetchManifestJson(
            const std::string& packageName,
            const std::string& version) const override;

    private:
        const WorkspaceMember* member(const std::string& packageName) const;

        Workspace ws_;
    };

} // namespace cajeta::buildtool
