/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_WORKSPACE_H
#define OPENORIENTEERING_MAP_HUB_WORKSPACE_H

#include <QString>

namespace OpenOrienteering {

/// Where Map Studio workspaces go when none is configured. On Windows this
/// is "Mapper Workspaces" in the user's profile folder: Documents and Desktop
/// are often redirected into OneDrive and are protected by Controlled folder
/// access, which silently refuses unrecognized apps such as a new Mapper.exe.
QString defaultMapHubWorkspaceRoot();
/// The default before 0.2.5 everywhere: "Mapper Workspaces" in Documents.
QString legacyMapHubWorkspaceRoot();
QString normalizedMapHubWorkspaceRoot(const QString &configured_root);
/// \p new_root when \p configured_root is the old default \p legacy_root
/// and that folder was never created (Mapper saves the default it shows,
/// even if creating it then failed); otherwise \p configured_root.
QString relocatedLegacyMapHubWorkspaceRoot(const QString &configured_root,
                                           const QString &legacy_root,
                                           const QString &new_root);
/// Creates \p root if needed and checks that a file can be written there.
/// Returns an empty string on success, otherwise a message for the user that
/// names the folder and gives the operating system's reason.
QString prepareMapHubWorkspaceRoot(const QString &root);
QString relocatedIosMapHubWorkspaceRoot(const QString &configured_root,
                                        const QString &documents_root);

} // namespace OpenOrienteering

#endif
