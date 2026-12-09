/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 */

#ifndef OPENORIENTEERING_MAP_STUDIO_SYNC_LIVE_T_H
#define OPENORIENTEERING_MAP_STUDIO_SYNC_LIVE_T_H

#include <QObject>
#include <QString>

/**
 * Two devices of one Map Studio account, each with its own sync controller,
 * against a real Cascade Map Studio server. Skipped unless
 * MAPPER_MAP_STUDIO_TEST_URL and MAPPER_MAP_STUDIO_TEST_TOKEN are set
 * (map-studio: tests/run_mapper_live_test.sh).
 */
class MapStudioSyncLiveTest : public QObject
{
	Q_OBJECT

private slots:
	void initTestCase();
	void devicesFollowEachOther();
	void cleanupTestCase();

private:
	QString url;
	QString token;
};

#endif
