/*
 *    Copyright 2026 Ethan O'Connor
 *
 *    This file is part of OpenOrienteering.
 *
 *    OpenOrienteering is free software: you can redistribute it and/or modify
 *    it under the terms of the GNU General Public License as published by
 *    the Free Software Foundation, either version 3 of the License, or
 *    (at your option) any later version.
 *
 *    OpenOrienteering is distributed in the hope that it will be useful,
 *    but WITHOUT ANY WARRANTY; without even the implied warranty of
 *    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *    GNU General Public License for more details.
 *
 *    You should have received a copy of the GNU General Public License
 *    along with OpenOrienteering.  If not, see <http://www.gnu.org/licenses/>.
 */

#ifndef OPENORIENTEERING_MAP_STUDIO_LIVE_T_H
#define OPENORIENTEERING_MAP_STUDIO_LIVE_T_H

#include <QObject>
#include <QString>

/**
 * Exercises Mapper's Map Studio client against a real Cascade Map Studio
 * server (API v2). See map_studio_live_t.cpp for the environment it needs.
 */
class MapStudioLiveTest : public QObject
{
	Q_OBJECT

private slots:
	void initTestCase();
	void identifiesServerAndAccount();
	void claimsSyncsAndPublishes();

private:
	QString url;
	QString token_a;
	QString token_b;
	QString admin;
};

#endif
