/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_HUB_WORKSPACE_T_H
#define OPENORIENTEERING_MAP_HUB_WORKSPACE_T_H

#include <QObject>

class MapHubWorkspaceTest : public QObject {
  Q_OBJECT
private slots:
  void initTestCase();
  void storesMacCredentialsInOwnerOnlyFile();
  void recordRoundTripsWithoutSecrets();
  void recordIsBoundToCanonicalMapPath();
  void readOnlyDocumentRoundTripsAndRejectsPathSubstitution();
  void validatesServerTransport();
  void hashesArtifactsExactly();
  void storesFieldAssetsByDigest();
  void completesBrowserMediatedConnection();
  void verifiedDownloadRequiresBoundRevisionHeaders();
  void canonicalizesOperationJsonExactly();
  void rejectsValuesOutsideOperationJsonProfile();
  void boundsZstdTransportFrames();
  void workingFileStateDecodesBoundedZstd();
  void capsStreamingZstdWindow();
  void pendingDraftRoundTripsAndCoalesces();
  void pendingDraftRejectsMovedOrMissingSnapshots();
  void relocatesStaleIosWorkspaceRoots();
  void relocatesNeverCreatedLegacyWorkspaceRoot();
  void explainsUnusableWorkspaceFolders();
  void preservesPublishedTileMatrixLimits();
  void preservesNativeAndWebMercatorMatrixSemantics();
  void rejectsManifestLayersWithoutMatrixMetadata();
  void replacesAuthorizedProjectCatalogsWithoutStaleEntries();
  void carriesValidatedCogMetadata();
  void keepsRasterCatalogWithVectorTemplates();
};

#endif
