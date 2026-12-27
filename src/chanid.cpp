/*
 * chanid.c
 *
 * Convert an id into an xmltvid.
 * How this is done depends on whether this is DVb/Freesat or Sky.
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

/*
 * to get asprintf definition
 */
//#define _GNU_SOURCE

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <ctype.h>
#include <locale.h>
#include <wchar.h>
#include <wctype.h>
#include <string>

#include "constants.h"
#include "chanid.h"
#include "lookup.h"
#include "log.h"

extern bool use_chanidents;
extern bool use_shortxmlids;
extern char * xmltvidformat;
extern bool custom_xmltvidformat;

struct str_lookup_table *channelid_table;

int load_channel_table(char *chanidfile) {
	if (load_lookup(&channelid_table, chanidfile)) {
		return FAILURE;
	}
	return SUCCESS;
}

/*
 * Lookup channel id
 * For DVB and Freesat, chanid is the ServiceID
 * If the key is not found then return a manufactured channel id
 */
const char *dvbxmltvid(int chanid, int tsid) {
	char *id;
	const char *c;

	if (use_chanidents && channelid_table) {
		asprintf(&id, "%d", chanid);
		c = slookup(channelid_table, id);
		free(id);
		if (c) {
			return c;
		} else {
			/* Also check SID.TSID */
			asprintf(&id, "%d.%d", chanid, tsid);
			c = slookup(channelid_table, id);
			free(id);
			if (c) {
				return c;
			} else {
				return NULL;
			}
		}
	}
	if (use_shortxmlids)
		asprintf(&id, "%d.dvb.guide", chanid);
	else
		asprintf(&id, "%d.%d.dvb.guide", chanid, tsid);
	return id;
}

// A loaded channel-id mapping retains precedence over a custom format.
bool useDvbXmltvFormat() {
	return custom_xmltvidformat && !(use_chanidents && channelid_table);
}

// DVB has no generally available logical channel or region number.
bool validDvbXmltvFormat() {
	if (!xmltvidformat || !*xmltvidformat) {
		log_message(ERROR, "empty DVB XMLTV ID format");
		return false;
	}
	for (const char *p = xmltvidformat; *p; ++p) {
		if (*p != '%')
			continue;
		++p;
		while (*p == '.' || (*p == '-' && p[1] == '.'))
			p += (*p == '-') ? 2 : 1;
		if (!*p || !strchr("%sitonNxXpP", *p)) {
			log_message(ERROR, "unsupported DVB XMLTV ID format specifier: %s", p);
			return false;
		}
	}
	return true;
}

// Convert UTF-8 case without changing the process-wide locale.
static std::string lowercaseName(const char *name, bool alnum_only) {
	locale_t utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", (locale_t)0);
	std::string result;
	if (!utf8) {
		// ASCII fallback if the UTF-8 locale is unavailable.
		for (const unsigned char *p = (const unsigned char *)name; *p; ++p)
			if (*p >= 0x80 || !alnum_only || isalnum(*p))
				result += (char)(*p >= 0x80 ? *p : tolower(*p));
		return result;
	}
	locale_t previous = uselocale(utf8);
	mbstate_t in_state = {}, out_state = {};
	size_t remaining = strlen(name);
	while (remaining) {
		wchar_t wc;
		size_t n = mbrtowc(&wc, name, remaining, &in_state);
		if (n == (size_t)-1 || n == (size_t)-2 || n == 0)
			break;
		if (!alnum_only || iswalnum(wc)) {
			char bytes[16];
			size_t written = wcrtomb(bytes, towlower(wc), &out_state);
			if (written != (size_t)-1)
				result.append(bytes, written);
		}
		name += n;
		remaining -= n;
	}
	uselocale(previous);
	freelocale(utf8);
	return result;
}

/*
 * Format a DVB XMLTV ID without XML escaping.
 * Missing required metadata produces an empty result, for numeric fallback.
 * A dot modifier makes the field optional, as in the Sky formatter.
 */
std::string formatDvbXmltvId(unsigned int sid, unsigned int tsid, unsigned int onid,
		const char *name, const char *shortname, const char *provider) {
	std::string result;
	for (const char *p = xmltvidformat; *p; ++p) {
		if (*p != '%') {
			result += *p;
			continue;
		}
		++p;
		bool prefix = false, postfix = false;
		while (*p == '.' || (*p == '-' && p[1] == '.')) {
			if (*p == '.') {
				prefix = true;
				++p;
			} else {
				postfix = true;
				p += 2;
			}
		}
		char number[16];
		const char *value = NULL;
		std::string field;
		switch (*p) {
			case '%': result += '%'; continue;
			case 's': case 'i': snprintf(number, sizeof(number), "%u", sid); value = number; break;
			case 't': snprintf(number, sizeof(number), "%u", tsid); value = number; break;
			case 'o': snprintf(number, sizeof(number), "%u", onid); value = number; break;
			case 'n': case 'N': value = name; break;
			case 'x': case 'X': value = shortname; break;
			case 'p': case 'P': value = provider; break;
			default: return "";
		}
		if (value && *value) {
			if (*p == 'N' || *p == 'X' || *p == 'P')
				field = lowercaseName(value, *p == 'N');
			else
				field = value;
		}
		if (field.empty()) {
			if (prefix || postfix)
				continue;
			return "";
		}
		if (prefix) result += '.';
		result += field;
		if (postfix) result += '.';
	}
	return result;
}

// Escape attribute values without the fixed-size XML text buffer.
std::string escapeXmltvId(const std::string &id) {
	std::string escaped;
	for (size_t i = 0; i < id.size(); ++i) {
		unsigned char c = id[i];
		switch (c) {
			case '&': escaped += "&amp;"; break;
			case '<': escaped += "&lt;"; break;
			case '>': escaped += "&gt;"; break;
			case '"': escaped += "&quot;"; break;
			case '\'': escaped += "&apos;"; break;
			case '\t': escaped += "&#9;"; break;
			case '\n': escaped += "&#10;"; break;
			case '\r': escaped += "&#13;"; break;
			default: if (c >= 0x20 && c != 0x7f) escaped += (char)c; break;
		}
	}
	return escaped;
}

/*
 * Lookup channel id (xmltvid) based on a string lookup
 * For Sky, the string is "sid,skynumber" which is unique
 * If the key is not found then return a manufactured channel id
 */
const char *formattedxmltvid(
		int channelnumber, 
		int channelid, 
		int sid, 
		unsigned int regionmask, 
		char *shortname,
		char *name,
		char *providername)
{
	char *chanid;
	char *returnstring;
	const char *c;

	if (shortname != NULL && use_shortxmlids) {
		asprintf(&returnstring, "%d.%s.%s.dvb.guide", sid, shortname,
				providername);
	} else {
		asprintf(&chanid, "%d.%d", channelnumber, sid);
		if (use_chanidents && channelid_table) {
			c = slookup(channelid_table, chanid);
			if (c == NULL)
			{
				free(chanid);
				asprintf(&chanid, "%d", sid);
				c = slookup(channelid_table, chanid);
			}
			if (c) {
				log_message(
						TRACE,
						"found match (%s) for channelnumber=%d sid=%d shortname=\"%s\" providername=\"%s\"",
						c, channelnumber, sid, shortname, providername);
				free(chanid);
				return c;
			} else {
				log_message(
						TRACE,
						"did not find match for channelnumber=%d sid=%d shortname=\"%s\" providername=\"%s\"",
						channelnumber, sid, shortname, providername);
				free(chanid);
				return NULL;
			}
		}
		int maxlen = 11+11+11+11 + strlen(xmltvidformat);
		if (providername != NULL)
			maxlen += strlen(providername);
		if (shortname != NULL)
			maxlen += strlen(shortname);
		//asprintf(&returnstring, "%s.%s.dvb.guide", chanid, providername);
		returnstring = (char*)calloc(1, maxlen+10);
		char *p = xmltvidformat;
		char *d = returnstring;
		char c;
		const char * prefix;
		const char * postfix;
		while ((c=*p++))
		{
			switch (c)
			{
				case '%':
					prefix = "";
					postfix = "";
doagain:
					switch ((c=*p++))
					{
						case '%': *d++ = c; break;
						case '-':
							switch ((c=*p++))
							{
								case '.':
									postfix = ".";
									goto doagain;
							}
							break;
						case '.':
							prefix = ".";
							goto doagain;
							break;
						case 's': d += sprintf(d, "%s%d%s", prefix, sid, postfix); break;
						case 'c': d += sprintf(d, "%s%d%s", prefix, channelnumber, postfix); break;
						case 'i': d += sprintf(d, "%s%d%s", prefix, channelid, postfix); break;
						case 'r': d += sprintf(d, "%s%x%s", prefix, regionmask, postfix); break;
						case 'R': if (regionmask != 0) { d += sprintf(d, "%s%x%s", prefix, regionmask, postfix); } break;
						case 'x': if (shortname) { d += sprintf(d, "%s%s%s", prefix, shortname, postfix); } break;
						case 'X': if (shortname) { 
									  for(const char*s=prefix;s && *s;) *d++ = tolower(*s++); 
									  for(const char*s=shortname;s && *s;) *d++ = tolower(*s++); 
									  for(const char*s=postfix;s && *s;) *d++ = tolower(*s++); 
								  } break;
						case 'n': if (name) { d += sprintf(d, "%s%s%s", prefix, name, postfix); } break;
						case 'N': if (name) { 
									  for(const char*s=prefix;s && *s;) *d++ = tolower(*s++); 
									  for(const char*s=name;s && *s;) if (isalnum(*s)) *d++ = tolower(*s++); else s++; 
									  for(const char*s=postfix;s && *s;) *d++ = tolower(*s++); 
								  } break;
						case 'p': if (providername) { d += sprintf(d, "%s%s%s", prefix, providername, postfix); } break;
						case 'P': if (providername) { 
									  for(const char*s=prefix;s && *s;) *d++ = tolower(*s++); 
									  for(const char*s=providername;s && *s;) *d++ = tolower(*s++); 
									  for(const char*s=postfix;s && *s;) *d++ = tolower(*s++); 
								  } break;
						default: 
							log_message(ERROR, "invalid xmltv format specifier '%c'", c);
							break;
					}
					break;
				default:
					*d++ = c; break;
					break;
			}
		}
		free(chanid);
	}
	return returnstring;
}
