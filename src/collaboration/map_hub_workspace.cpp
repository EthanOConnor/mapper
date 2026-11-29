/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#include "map_hub_workspace.h"

#include <filesystem>
#include <system_error>

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStandardPaths>
#include <QUuid>

namespace OpenOrienteering {

namespace {

QString workspaceFolderName() {
  return QCoreApplication::translate("MapHubDialog", "Mapper Workspaces");
}

/// Writes and removes a probe file in \p directory. Returns the reason it
/// failed (the operating system's message), or an empty string.
QString writeProbeError(const QString &directory) {
  QFile probe(QDir(directory).filePath(
      QStringLiteral(".mapper-write-check-") +
      QUuid::createUuid().toString(QUuid::WithoutBraces)));
  if (!probe.open(QIODevice::WriteOnly | QIODevice::NewOnly))
    return probe.errorString();
  auto const written = probe.write("x", 1) == 1;
  auto const error = probe.errorString();
  probe.close();
  probe.remove();
  return written ? QString{} : error;
}

} // namespace

QString defaultMapHubWorkspaceRoot() {
#if defined(Q_OS_ANDROID)
  return QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation))
      .filePath(QStringLiteral("map-hub-workspaces"));
#elif defined(Q_OS_WIN)
  return QDir(QStandardPaths::writableLocation(QStandardPaths::HomeLocation))
      .filePath(workspaceFolderName());
#else
  return legacyMapHubWorkspaceRoot();
#endif
}

QString legacyMapHubWorkspaceRoot() {
  return QDir(QStandardPaths::writableLocation(
                  QStandardPaths::DocumentsLocation))
      .filePath(workspaceFolderName());
}

QString relocatedLegacyMapHubWorkspaceRoot(const QString &configured_root,
                                           const QString &legacy_root,
                                           const QString &new_root) {
  auto const configured = QDir::cleanPath(configured_root.trimmed());
  auto const legacy = QDir::cleanPath(legacy_root.trimmed());
  if (configured.isEmpty() || legacy.isEmpty() || new_root.isEmpty())
    return configured_root;
#ifdef Q_OS_WIN
  auto const sensitivity = Qt::CaseInsensitive;
#else
  auto const sensitivity = Qt::CaseSensitive;
#endif
  if (configured.compare(legacy, sensitivity) != 0 ||
      QFileInfo::exists(configured))
    return configured_root;
  return new_root;
}

QString prepareMapHubWorkspaceRoot(const QString &root) {
  auto const shown = QDir::toNativeSeparators(root);
  QString reason;
  std::error_code error;
  std::filesystem::create_directories(
      std::filesystem::path(root.toStdU16String()), error);
  if (error) {
    // The failing call's own error: a Win32 code on Windows, errno elsewhere.
    // qt_error_string formats it in Unicode (MSVC's message() is ANSI).
    reason = qt_error_string(error.value());
  } else if (!QFileInfo(root).isDir()) {
    reason = QCoreApplication::translate("MapHubDialog",
                                         "A file with this name is in the way.");
  } else {
    // A folder can exist and still refuse new files (Controlled folder
    // access does this), so write one.
    reason = writeProbeError(root);
  }
  if (reason.isEmpty())
    return {};
  auto message =
      QCoreApplication::translate(
          "MapHubDialog", "Mapper could not create or write to the workspace "
                          "folder:\n%1\n\n%2")
          .arg(shown, reason);
#ifdef Q_OS_WIN
  message += QStringLiteral("\n\n") +
             QCoreApplication::translate(
                 "MapHubDialog",
                 "Windows Security's Controlled folder access blocks apps it "
                 "does not recognize from Documents, Desktop and similar "
                 "folders. Choose a folder outside them, or allow Mapper.exe "
                 "under Ransomware protection in Windows Security.");
#endif
  return message;
}

QString relocatedIosMapHubWorkspaceRoot(const QString &configured_root,
                                        const QString &documents_root) {
  auto root = QDir::cleanPath(configured_root.trimmed());
  auto current_documents = QDir::cleanPath(documents_root.trimmed());
  if (root.isEmpty() || current_documents.isEmpty())
    return configured_root;

  const auto container_marker = QStringLiteral("/Containers/Data/Application/");
  const auto marker_position = root.indexOf(container_marker);
  if (marker_position < 0 ||
      (!root.startsWith(
           QLatin1String("/var/mobile/Containers/Data/Application/")) &&
       !root.startsWith(
           QLatin1String("/private/var/mobile/Containers/Data/Application/"))))
    return configured_root;

  const auto documents_marker = QStringLiteral("/Documents");
  const auto documents_position =
      root.indexOf(documents_marker, marker_position + container_marker.size());
  if (documents_position < 0)
    return configured_root;
  const auto suffix_position = documents_position + documents_marker.size();
  if (suffix_position < root.size() &&
      root.at(suffix_position) != QLatin1Char('/'))
    return configured_root;

  return QDir::cleanPath(current_documents + root.mid(suffix_position));
}

QString normalizedMapHubWorkspaceRoot(const QString &configured_root) {
  if (configured_root.trimmed().isEmpty())
    return defaultMapHubWorkspaceRoot();
#ifdef Q_OS_WIN
  return relocatedLegacyMapHubWorkspaceRoot(configured_root,
                                            legacyMapHubWorkspaceRoot(),
                                            defaultMapHubWorkspaceRoot());
#elif defined(Q_OS_IOS)
  return relocatedIosMapHubWorkspaceRoot(
      configured_root,
      QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation));
#else
  return configured_root;
#endif
}

} // namespace OpenOrienteering
