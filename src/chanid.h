#ifndef __CHANID_H__
#define __CHANID_H__

/*
 * chanid.h
 *
 * Routines for converting from an channel id to a xmltvid.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string>

#define CHANIDENTS    "channel_ids"

extern int load_channel_table(char *chanidfile);
extern const char *dvbxmltvid(int chanid, int tsid);
extern bool useDvbXmltvFormat();
extern bool validDvbXmltvFormat();
extern std::string formatDvbXmltvId(unsigned int sid, unsigned int tsid, unsigned int onid,
        const char *name, const char *shortname, const char *provider);
extern std::string escapeXmltvId(const std::string &id);
extern const char *formattedxmltvid(
		int skynumber, 
		int channelid, 
		int sid, 
		unsigned int regionmask, 
		char *shortname,
		char *name,
		char *provider);

#endif
