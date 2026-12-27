/*
 * dvbepg.cpp
 *
 * Parse DVB or Freesat EPG data and generate an xmltv file.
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

#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/errno.h>
#include <string>
#include <vector>
#include <map>
#include <set>

#include "libsi/util.h"
#include "sitables.h"
#include "dvb_epg.h"
#include "freesat_epg.h"
#include "constants.h"
#include "dvb_info.h"
#include "dvb_text.h"
#include "dvb_parse.h"
#include "lookup.h"
#include "chanid.h"
#include "stats.h"
#include "log.h"
#include "filter.h"

extern int timeout;
extern int time_offset;
extern bool ignore_bad_dates;
extern bool ignore_updates;

extern time_t start_of_period; // only print programmes that fall between this...
extern time_t end_of_period; // ...and this

extern int dvb_eit_pid;

static int packet_count = 0;
static int programme_count = 0;
static int update_count = 0;
static int crcerr_count = 0;
static int invalid_date_count = 0;

typedef struct chninfo {
	struct chninfo *next;
	int sid;
	int eid;
	int ver;
	char *sname;
} chninfo_t;

static struct chninfo *channels;
static DvbChannel * fullChannels;

// SDT and EIT can arrive in either order. Only custom IDs need deferred output.
struct PendingProgramme {
	uint64_t key;
	time_t start, stop;
	std::vector<u_char> descriptors;
};

static std::vector<PendingProgramme> pendingProgrammes;
static std::map<uint64_t, std::string> customChannelIds;

static uint64_t serviceKey(unsigned int onid, unsigned int tsid, unsigned int sid) {
	return ((uint64_t)onid << 32) | ((uint64_t)tsid << 16) | sid;
}

enum CR {
	LANGUAGE, VIDEO, AUDIO, SUBTITLES
};
enum ER {
	TITLE, SUB_TITLE
};

int64_t getTime()
{
	struct timeval tv;
	if (gettimeofday(&tv, NULL) == 0)
		return tv.tv_sec*1000000LL + tv.tv_usec;
	return 0;
}

int64_t finishTime;
void setTimeoutDeadline()
{
	finishTime = getTime() + timeout*1000000LL;
}

/*
 * Parse 0x4D Short Event Descriptor
 */
static void parseEventDescription(void *data, enum ER round) {
	assert(GetDescriptorTag(data) == 0x4D);
	struct descr_short_event *evtdesc = CastShortEventDescriptor(data);
	char evt[256];
	char dsc[256];

	int evtlen = evtdesc->event_name_length;
	if (round == TITLE) {
		if (!evtlen)
			return;
		memcpy(evt, (char *) &evtdesc->data, evtlen);
		evt[evtlen] = '\0';
		printf("\t<title lang=\"%s\">%s</title>\n", lookup_language(
				&evtdesc->lang_code1), convert_text(evt));
		return;
	}

	if (round == SUB_TITLE) {
		int dsclen = evtdesc->data[evtlen];
		memcpy(dsc, (char *) &evtdesc->data[evtlen + 1], dsclen);
		dsc[dsclen] = '\0';

		if (*dsc) {
			const char *d = convert_text(dsc);
			if (d && *d)
				printf("\t<sub-title lang=\"%s\">%s</sub-title>\n",
						lookup_language(&evtdesc->lang_code1), d);
		}
	}
}

/*
 * Collect 0x4E Extended Event Descriptors by language and descriptor number.
 * Each event has its own collection, regardless of descriptor transmission order.
 */
struct ExtendedEventLanguage {
	u_char language[3];
	const descr_extended_event *parts[16];
};

/*
 * Check the item pairs and text length before using any descriptor data.
 */
static bool validLongEventDescription(const descr_extended_event *levt) {
	if (levt->descriptor_length < 6 ||
			levt->descriptor_number > levt->last_descriptor_number)
		return false;

	const u_char *p = levt->data;
	const u_char *end = (const u_char *) levt + DESCR_GEN_LEN + levt->descriptor_length;
	if (levt->length_of_items >= end - p)
		return false;

	const u_char *items_end = p + levt->length_of_items;
	while (p < items_end) {
		// Each item consists of two length-prefixed DVB strings.
		for (int i = 0; i < 2; i++) {
			if (p == items_end)
				return false;
			int len = *p++;
			if (len > items_end - p)
				return false;
			p += len;
		}
	}

	return *p <= end - p - 1;
}

static void collectLongEventDescription(const descr_extended_event *levt,
		std::vector<ExtendedEventLanguage> &languages) {
	if (!validLongEventDescription(levt)) {
		log_message(WARNING, "invalid extended event descriptor");
		return;
	}

	const u_char *language = &levt->lang_code1;
	size_t i;
	for (i = 0; i < languages.size(); i++) {
		if (memcmp(languages[i].language, language, 3) == 0)
			break;
	}
	if (i == languages.size()) {
		ExtendedEventLanguage group = {};
		memcpy(group.language, language, 3);
		languages.push_back(group);
	}

	// Keep the first valid descriptor for a given language and number.
	if (!languages[i].parts[levt->descriptor_number])
		languages[i].parts[levt->descriptor_number] = levt;
}

/*
 * Decode an already validated descriptor without opening or closing XML tags.
 */
static void parseLongEventDescription(const descr_extended_event *levt,
		std::string &description, DvbTextEncoding &text_encoding) {
	char dsc[256];
	const u_char *p = levt->data;
	const u_char *items_end = p + levt->length_of_items;
	while (p < items_end) {
		int name_len = *p++;
		memcpy(dsc, p, name_len);
		dsc[name_len] = '\0';
		description += convert_text(dsc);
		description += ": ";
		p += name_len;

		int value_len = *p++;
		memcpy(dsc, p, value_len);
		dsc[value_len] = '\0';
		description += convert_text(dsc);
		description += "; ";
		p += value_len;
	}
	int len = *p++;
	if (len) {
		memcpy(dsc, p, len);
		dsc[len] = '\0';
		description += convert_text(dsc, &text_encoding);
	}
}

static void writeLongEventDescriptions(const std::vector<ExtendedEventLanguage> &languages) {
	for (size_t i = 0; i < languages.size(); i++) {
		std::string description;
		DvbTextEncoding text_encoding = {};
		for (int j = 0; j < 16; j++) {
			if (languages[i].parts[j])
				parseLongEventDescription(languages[i].parts[j], description, text_encoding);
		}
		// Even incomplete descriptor sequences must produce well-formed XML.
		if (!description.empty())
			printf("\t<desc lang=\"%s\">%s</desc>\n",
					lookup_language(languages[i].language), description.c_str());
	}
}

/*
 * Parse 0x50 Component Descriptor.
 * video is a flag, 1=> output the video information, 0=> output the
 * audio information.  seen is a pointer to a counter to ensure we
 * only output the first one of each (XMLTV can't cope with more than
 * one)
 */
static void parseComponentDescription(void *data, enum CR round, int *seen) {
	assert(GetDescriptorTag(data) == 0x50);
	struct descr_component *dc = CastComponentDescriptor(data);

	switch (dc->stream_content) {
	case 0x01: // Video Info
		if (round == VIDEO && !*seen) {
			//if ((dc->component_type-1)&0x08) //HD TV
			//if ((dc->component_type-1)&0x04) //30Hz else 25
			printf("\t<video>\n");
			printf("\t\t<aspect>%s</aspect>\n", lookup_aspect(
					(dc->component_type - 1) & 0x03));
			printf("\t</video>\n");
			(*seen)++;
		}
		break;
	case 0x02: // Audio Info
		if (round == AUDIO && !*seen) {
			printf("\t<audio>\n");
			printf("\t\t<stereo>%s</stereo>\n",
					lookup_audio(dc->component_type));
			printf("\t</audio>\n");
			(*seen)++;
		}
		if (round == LANGUAGE) {
			if (!*seen) {
				printf("\t<language>%s</language>\n", lookup_language(
						&dc->lang_code1));
			} else {
				//printf("\t<!--language>%s</language-->\n", lookup_language(&dc->lang_code1));
			}
			(*seen)++;
		}
		break;
		//case 0x03: // Teletext Info
		//if (round == SUBTITLES) {
		// FIXME: is there a suitable XMLTV output for this?
		// if ((dc->component_type)&0x10) //subtitles
		// if ((dc->component_type)&0x20) //subtitles for hard of hearing
		//printf("\t<subtitles type=\"teletext\">\n");
		//printf("\t\t<language>%s</language>\n", lookup_language(&dc->lang_code1));
		//printf("\t</subtitles>\n");
		//}
		//break;
		// case 0x04: // AC3 info
	}
}

static inline void set_bit(int *bf, int b) {
	int i = b / 8 / sizeof(int);
	int s = b % (8 * sizeof(int));
	bf[i] |= (1 << s);
}

static inline bool get_bit(int *bf, int b) {
	int i = b / 8 / sizeof(int);
	int s = b % (8 * sizeof(int));
	return bf[i] & (1 << s);
}

/*
 * Parse 0x54 Content Descriptor
 */
static void parseContentDescription(u_char *data) {
	assert(GetDescriptorTag(data) == 0x54);
	struct descr_content *dc = CastContentDescriptor(data);
	int once[256 / 8 / sizeof(int)] = { 0, };
	u_char *p;
	for (p = (u_char *) (&dc->data); p < (u_char *) (data
			+ dc->descriptor_length); p += NIBBLE_CONTENT_LEN) {
		struct nibble_content *nc = (struct nibble_content *) p;
		int c1 = (nc->content_nibble_level_1 << 4) + nc->content_nibble_level_2;
#ifdef CATEGORY_UNKNOWN
		int c2 = (nc->user_nibble_1 << 4) + nc->user_nibble_2;
#endif
		if (c1 > 0 && !get_bit(once, c1)) {
			set_bit(once, c1);
			const char *c = lookup_description(c1);
			if (c)
				if (c[0])
					printf("\t<category>%s</category>\n", c);
#ifdef CATEGORY_UNKNOWN
			else
				printf("\t<!--category>%s %02X %02X</category-->\n", c + 1, c1, c2);
			else
				printf("\t<!--category>%02X %02X</category-->\n", c1, c2);
#endif
		}
		// This is weird in the uk, they use user but not content, and almost the same values
	}
}

/*
 * Parse 0x55 Rating Descriptor
 */
static void parseRatingDescription(u_char *data) {
	assert(GetDescriptorTag(data) == 0x55);
	struct descr_parental_rating *pr = CastParentalRatingDescriptor(data);
	u_char *p;
	for (p = (u_char *) (&pr->data); p < (u_char *) (data
				+ pr->descriptor_length); p += PARENTAL_RATING_ITEM_LEN) {
		struct parental_rating_item *pr = (struct parental_rating_item *) p;
		switch (pr->rating) {
			case 0x00: /*undefined */
				break;
			case 0x01 ... 0x0F:
				printf("\t<rating system=\"dvb\">\n");
				printf("\t\t<value>%d</value>\n", pr->rating + 3);
				printf("\t</rating>\n");
				break;
			case 0x10 ... 0xFF: /*broadcaster defined */
				break;
		}
	}
}

/*
 * Parse 0x5F Private Data Specifier
 */
static int parsePrivateDataSpecifier(void *data) {
	assert(GetDescriptorTag(data) == 0x5F);
	return GetPrivateDataSpecifier(data);
}

static void parseServiceDescription(void *data) {
	assert(GetDescriptorTag(data) == 0x48);
	struct descr_service *pr = CastServiceDescriptor(data);
	log_message(DEBUG, "got a service descriptor %d", pr->provider_name_length);
}

/*
 * Check descriptor payload lengths before any descriptor-specific fields
 * are accessed. The generic header and declared payload are already in bounds.
 */
static bool validDescriptorPayload(u_char *data) {
	size_t len = GetDescriptorLength(data);
	switch (GetDescriptorTag(data)) {
		case 0x48: // service descriptor
			return len >= DESCR_SERVICE_LEN - DESCR_GEN_LEN;
		case 0x4D: { // short event descriptor
			if (len < 5)
				return false;
			struct descr_short_event *evt = CastShortEventDescriptor(data);
			size_t name_len = evt->event_name_length;
			if (name_len > len - 5)
				return false;
			return evt->data[name_len] <= len - 5 - name_len;
		}
		case 0x4E:
			return validLongEventDescription(CastExtendedEventDescriptor(data));
		case 0x50:
			return len >= DESCR_COMPONENT_LEN - DESCR_GEN_LEN;
		case 0x54:
			return len % NIBBLE_CONTENT_LEN == 0;
		case 0x55:
			return len % PARENTAL_RATING_ITEM_LEN == 0;
		case 0x5F:
			return len >= 4;
		default:
			return true;
	}
}

/*
 * Parse Descriptor
 * Tags should be output in this order:
 *
 * 'title', 'sub-title', 'desc', 'credits', 'date', 'category', 'language',
 * 'orig-language', 'length', 'icon', 'url', 'country', 'episode-num',
 * 'video', 'audio', 'previously-shown', 'premiere', 'last-chance',
 * 'new', 'subtitles', 'rating', 'star-rating'
 */
static void parseDescription(u_char *data, size_t len) {
	int round, pds = 0;

	for (round = 0; round < 8; round++) {
		int seen = 0; // no title/language/video/audio/subtitles seen in this round
		std::vector<ExtendedEventLanguage> extended_events;
		u_char *p;
		for (p = data; data + len - p >= DESCR_GEN_LEN; p += DESCR_GEN_LEN
				+ GetDescriptorLength(p)) {
			if (DESCR_GEN_LEN + GetDescriptorLength(p) > (size_t) (data + len - p))
				break;
			if (!validDescriptorPayload(p))
				continue;
			struct descr_gen *desc = (struct descr_gen *) p;
			switch (GetDescriptorTag(desc)) {
				case 0:
					break;
				case 0x48: //service_description
					parseServiceDescription(desc);
					break;
				case 0x4D: //short evt desc, [title] [sub-title]
					// there can be multiple language versions of these
					if (round == 0) {
						parseEventDescription(desc, TITLE);
					} else if (round == 1)
						parseEventDescription(desc, SUB_TITLE);
					break;
				case 0x4E: //long evt descriptor [desc]
					if (round == 2)
						collectLongEventDescription(CastExtendedEventDescriptor(desc), extended_events);
					break;
				case 0x50: //component desc [language] [video] [audio] [subtitles]
					if (round == 4)
						parseComponentDescription(desc, LANGUAGE, &seen);
					else if (round == 5)
						parseComponentDescription(desc, VIDEO, &seen);
					else if (round == 6)
						parseComponentDescription(desc, AUDIO, &seen);
					else if (round == 7)
						parseComponentDescription(desc, SUBTITLES, &seen);
					break;
				case 0x53: // CA Identifier Descriptor
					break;
				case 0x54: // content desc [category]
					if (round == 3)
						parseContentDescription((u_char *) desc);
					break;
				case 0x55: // Parental Rating Descriptor [rating]
					if (round == 7)
						parseRatingDescription((u_char *) desc);
					break;
				case 0x5f: // Private Data Specifier
					pds = parsePrivateDataSpecifier(desc);
					break;
				case 0x64: // Data broadcast desc - Text Desc for Data components
					break;
				case 0x69: // Programm Identification Label
					break;
				case 0x81: // TODO ???
					if (pds == 5) // ARD_ZDF_ORF
						break;
				case 0x82: // VPS (ARD, ZDF, ORF)
					if (pds == 5) // ARD_ZDF_ORF
						// TODO: <programme @vps-start="???">
						break;
				case 0x4F: // Time Shifted Event
				case 0x52: // Stream Identifier Descriptor
				case 0x5E: // Multi Lingual Component Descriptor
				case 0x83: // Logical Channel Descriptor (some kind of news-ticker on ARD-MHP-Data?)
				case 0x84: // Preferred Name List Descriptor
				case 0x85: // Preferred Name Identifier Descriptor
				case 0x86: // Eacem Stream Identifier Descriptor
				default:
					break;
			}
		}
		if (round == 2)
			writeLongEventDescriptions(extended_events);
	}
}

/*
 * Validate the complete descriptor loop and check for at least one valid title.
 * Skip malformed descriptor payloads when their outer framing is still valid.
 */
static bool validateDescription(u_char *data, size_t len) {
	bool has_title = false;
	u_char *p;
	for (p = data; p < data + len; p += DESCR_GEN_LEN + GetDescriptorLength(p)) {
		if ((size_t) (data + len - p) < DESCR_GEN_LEN ||
				DESCR_GEN_LEN + GetDescriptorLength(p) > (size_t) (data + len - p)) {
			log_message(WARNING, "descriptor extends beyond event descriptor loop");
			return false;
		}
		if (!validDescriptorPayload(p)) {
			log_message(WARNING, "invalid descriptor payload: tag 0x%02x", GetDescriptorTag(p));
			continue;
		}
		if (GetDescriptorTag(p) == 0x4D && CastShortEventDescriptor(p)->event_name_length)
			has_title = true;
	}
	return has_title;
}

/*
 * Use the routine specified in ETSI EN 300 468 V1.4.1, {{{
 * "Specification for Service Information in Digital Video Broadcasting"
 * to convert from Modified Julian Date to Year, Month, Day.
 */
static void parseMJD(long int mjd, struct tm *t) {
	int year = (int) ((mjd - 15078.2) / 365.25);
	int month = (int) ((mjd - 14956.1 - (int) (year * 365.25)) / 30.6001);
	int day = mjd - 14956 - (int) (year * 365.25) - (int) (month * 30.6001);
	int i = (month == 14 || month == 15) ? 1 : 0;
	year += i;
	month = month - 2 - i * 12;

	t->tm_mday = day;
	t->tm_mon = month;
	t->tm_year = year;
	t->tm_isdst = -1;
	t->tm_wday = t->tm_yday = 0;
}

/*
 * Report the broadcast UTC time without changing the system clock.
 * A TDT contains exactly five bytes of UTC data and no CRC.
 */
static bool reportTDT(const u_char *data, size_t len) {
	if (len != TDT_LEN) {
		log_message(WARNING, "invalid TDT section length: %zu", len);
		return false;
	}
	const tdt_t *tdt = (const tdt_t *) data;
	if (tdt->section_syntax_indicator
			|| !CheckBcdChar(tdt->utc_time_h)
			|| !CheckBcdChar(tdt->utc_time_m)
			|| !CheckBcdChar(tdt->utc_time_s)
			|| BcdCharToInt(tdt->utc_time_h) > 23
			|| BcdCharToInt(tdt->utc_time_m) > 59
			|| BcdCharToInt(tdt->utc_time_s) > 59) {
		log_message(WARNING, "invalid TDT UTC time or section syntax");
		return false;
	}

	// MJD 40587 is 1970-01-01. Use 64-bit arithmetic to avoid overflow.
	int64_t seconds = (int64_t) (HILO(tdt->utc_mjd) - 40587) * 86400
			+ BcdTimeToSeconds(tdt->utc_time);
	time_t broadcast_time = (time_t) seconds;
	time_t system_time = time(NULL);
	struct tm broadcast_tm, system_tm;
	char broadcast_str[64], system_str[64];
	if ((int64_t) broadcast_time != seconds || system_time == (time_t) -1
			|| !gmtime_r(&broadcast_time, &broadcast_tm)
			|| !localtime_r(&system_time, &system_tm)
			|| !strftime(broadcast_str, sizeof(broadcast_str), "%Y-%m-%d %H:%M:%S UTC", &broadcast_tm)
			|| !strftime(system_str, sizeof(system_str), "%Y-%m-%d %H:%M:%S %z", &system_tm)) {
		log_message(WARNING, "unable to convert TDT or system time");
		return false;
	}
	log_message(INFO, "TDT: %s, system: %s, difference (TDT - system): %+.0f seconds",
			broadcast_str, system_str, difftime(broadcast_time, system_time));
	return true;
}

static void writeProgramme(const char *xmltvid, time_t start_time,
		time_t stop_time, u_char *data, size_t len) {
	char date_strbuf[256];
	printf("<programme channel=\"%s\" ", xmltvid);
	strftime(date_strbuf, sizeof(date_strbuf),
			"start=\"%Y%m%d%H%M%S %z\"", localtime(&start_time));
	printf("%s ", date_strbuf);
	strftime(date_strbuf, sizeof(date_strbuf),
			"stop=\"%Y%m%d%H%M%S %z\"", localtime(&stop_time));
	printf("%s>\n ", date_strbuf);
	parseDescription(data, len);
	printf("</programme>\n");
}

/*
 * Parse Event Information Table
 */
static void parseEIT(u_char *data, size_t len) {
	if (len < EIT_LEN + 4) {
		log_message(WARNING, "EIT section too short");
		return;
	}
	struct eit *e = (struct eit *) data;
	u_char *p;
	struct tm dvb_time;

	len -= 4; //remove CRC

	for (p = (u_char *) (&e->data); p < (u_char *) (data + len); p
			+= EIT_EVENT_LEN + GetEITDescriptorsLoopLength(p)) {
		if ((size_t) (data + len - p) < EIT_EVENT_LEN) {
			log_message(WARNING, "truncated EIT event header");
			break;
		}
		size_t descriptors_len = GetEITDescriptorsLoopLength(p);
		if (descriptors_len > (size_t) (data + len - p) - EIT_EVENT_LEN) {
			log_message(WARNING, "EIT descriptor loop extends beyond section");
			break;
		}
		struct eit_event *evt = (struct eit_event *) p;
		// Validate before recording the event in the duplicate cache.
		if (!validateDescription((u_char *) (&evt->data), descriptors_len))
			continue;
		int skip_current_event = 0;
		struct chninfo *c;
		// find existing information?
		for (c = channels; c != NULL; c = c->next) {
			// found it
			if (c->sid == HILO(e->service_id)
					&& (c->eid == HILO(evt->event_id))) {
				if (c->ver <= e->version_number) // seen it before or its older FIXME: wrap-around to 0
					skip_current_event = 1;
				else {
					c->ver = e->version_number; // update outputted version
					update_count++;
					if (ignore_updates)
						skip_current_event = 1;
					break;
				}
			}
		}

		if (skip_current_event) continue;

		// its a new program
		if (c == NULL) {
			chninfo_t *nc = (chninfo_t *) malloc(sizeof(struct chninfo));
			nc->sid = HILO(e->service_id);
			nc->eid = HILO(evt->event_id);
			nc->ver = e->version_number;
			nc->sname = strdup("not-yet-known");
			nc->next = channels;
			channels = nc;
		}

		/* we have more data, refresh alarm */
		if (timeout)
		{
			setTimeoutDeadline();
			//alarm(timeout);
		}

		parseMJD(HILO(evt->mjd), &dvb_time);

		dvb_time.tm_sec = BcdCharToInt(evt->start_time_s);
		dvb_time.tm_min = BcdCharToInt(evt->start_time_m);
		dvb_time.tm_hour = BcdCharToInt(evt->start_time_h) + time_offset;
		time_t start_time = timegm(&dvb_time);

		dvb_time.tm_sec += BcdCharToInt(evt->duration_s);
		dvb_time.tm_min += BcdCharToInt(evt->duration_m);
		dvb_time.tm_hour += BcdCharToInt(evt->duration_h);
		time_t stop_time = timegm(&dvb_time);

		time_t now;
		time(&now);
		// basic bad date check. if the program ends before this time yesterday, or two weeks from today, forget it.
		if ((difftime(stop_time, now) < -24 * 60 * 60) || (difftime(now,
						stop_time) > 14 * 24 * 60 * 60)) {
			invalid_date_count++;
			if (ignore_bad_dates)
				continue;
		}
		programme_count++;

		if ((start_time >= start_of_period) && (start_time < end_of_period)) {
			u_char *descriptors = (u_char *) &evt->data;
			if (useDvbXmltvFormat()) {
				PendingProgramme pending;
				pending.key = serviceKey(HILO(e->original_network_id), GetTSId(e), GetServiceId(e));
				pending.start = start_time;
				pending.stop = stop_time;
				pending.descriptors.assign(descriptors, descriptors + descriptors_len);
				pendingProgrammes.push_back(pending);
			} else {
				const char *xmltvid = dvbxmltvid(GetServiceId(e), GetTSId(e));
				if (xmltvid != NULL)
					writeProgramme(xmltvid, start_time, stop_time, descriptors, descriptors_len);
			}
		}
	}
}

/*
 * Read up to count bytes, retrying interrupted reads and stopping at EOF.
 */
static ssize_t readFully(int fd, u_char *buf, size_t count) {
	size_t done = 0;
	while (done < count) {
		ssize_t r = read(fd, buf + done, count - done);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			break;
		done += r;
	}
	return done;
}

/*
 * Files and pipes contain a byte stream of concatenated DVB sections.
 * Read the three-byte header first, then exactly the declared payload.
 */
static int readSection(int fd, u_char *buf, size_t capacity) {
	const size_t header_len = sizeof(struct si_tab);
	ssize_t r = readFully(fd, buf, header_len);
	if (r == 0)
		return 0; // Clean end of input.
	if (r < 0) {
		log_message(ERROR, "section header read error: %s", strerror(errno));
		return -1;
	}
	if ((size_t) r != header_len) {
		log_message(ERROR, "truncated section header at end of input");
		return -1;
	}

	size_t payload_len = GetSectionLength(buf);
	if (payload_len > capacity - header_len) {
		log_message(ERROR, "section length %zu exceeds input buffer", payload_len);
		return -1;
	}

	r = readFully(fd, buf + header_len, payload_len);
	if (r < 0) {
		log_message(ERROR, "section payload read error: %s", strerror(errno));
		return -1;
	}
	if ((size_t) r != payload_len) {
		log_message(ERROR, "truncated section payload at end of input");
		return -1;
	}
	return header_len + payload_len;
}

/*
 * Read EIT segments from DVB-demuxer
 */
void readEventTables(int format, cFilter* filters)
{
	int r = 0;
	u_char buf[1 << 12];
	size_t l;
	int compressed;
	int uncompressed;
	float ratio;
	int64_t lastReadTime = 0;
	bool tdt_reported = false;
	const int eit_pid = format == DATA_FORMAT_FREESAT ? FREESAT_EIT_PID : dvb_eit_pid;

	if (filters)
	{
		alarm(0);
		setTimeoutDeadline();
		lastReadTime = getTime();
	}

	while (1) {
		int pid = eit_pid;
		if (filters)
		{
			if ((getTime() - finishTime) >= 0) {
				log_message(DEBUG, "timeout occurred");
				break;
			}
			r = 0;
			int fd = filters->Poll(5000, &pid);
			if (fd > 0)
			{
				r = read(fd, buf, sizeof(buf));
				if (r > 0)
				{
					lastReadTime = getTime();
				}
				else if (r == 0)
				{
					if ((getTime() - lastReadTime) > 2000)
					{
						log_message(DEBUG, "did not read any more");
						break;
					}
				}
				else
				{
					if (errno != ETIMEDOUT)
						log_message(ERROR, "pid read error %d", errno);
				}
			}
		}
		else
		{
			r = readSection(STDIN_FILENO, buf, sizeof(buf));
			if (r <= 0)
				break;
		}
		// No section was returned by the demuxer.
		if (r <= 0)
			continue;
		packet_count++;
		if ((size_t) r < sizeof(struct si_tab)) {
			log_message(WARNING, "section header too short");
			continue;
		}
		// File input contains raw sections. Infer the PID from EIT/SDT table IDs.
		if (!filters) {
			if (GetTableId(buf) == 0x42 || GetTableId(buf) == 0x46)
				pid = DVB_SDT_PID;
			else if (GetTableId(buf) < 0x4e || GetTableId(buf) > 0x6f)
				continue;
		}
		struct si_tab *tab = (struct si_tab *) buf;
		if (GetTableId(tab) == 0) {
			continue;
		}
		l = sizeof(struct si_tab) + GetSectionLength(tab);
		if (l != (size_t) r) {
			log_message(WARNING, "section length mismatch: declared %zu, received %d", l, r);
			continue;
		}
		log_message(TRACE, "tableid %d len %zu totallen %d.", GetTableId(tab), l, r);
		// Unlike TOT, TDT has no CRC. Report the first valid TDT only.
		if (pid == DVB_TDT_PID && GetTableId(tab) == 0x70) {
			if (!tdt_reported)
				tdt_reported = reportTDT(buf, l);
		} else if (!SI::CRC32::isValid((const char *) buf, r)) {
			log_message(ERROR, "data or length is wrong for pid %d (0x%x) tableid %d (0x%x), len %d. skipping packet.",pid, pid, GetTableId(tab), GetTableId(tab), r);
			crcerr_count++;
		} else {
			if (pid == DVB_SDT_PID && (GetTableId(tab) == 0x42 || GetTableId(tab) == 0x46)) {
				if (l >= SDT_LEN + 4)
					parseSDT(buf, l, &fullChannels);
				else
					log_message(WARNING, "SDT section too short");
			} else if (pid == eit_pid) {
				parseEIT(buf, l);
			}
		}
		log_message(
				TRACE,
				"Status: %d pkts, %d prgms, %d updates, %d invalid, %d CRC err",
				packet_count, programme_count, update_count,
				invalid_date_count, crcerr_count);
	}
	uncompressed = get_stat("freesathuffman.uncompressed");
	compressed = get_stat("freesathuffman.compressed");
	ratio = (compressed>0)?uncompressed / compressed:1;
	log_message(DEBUG, "freesat huffman average expansion ratio: %f", ratio);
}

// Resolve a single ID for each service triplet, for both channels and events.
static void resolveCustomChannelIds() {
	std::map<uint64_t, DvbChannel *> services;
	for (DvbChannel *c = fullChannels; c != NULL; c = c->next)
		services[serviceKey(c->Nid, c->Tid, c->Sid)] = c;
	for (size_t i = 0; i < pendingProgrammes.size(); ++i)
		services.insert(std::make_pair(pendingProgrammes[i].key, (DvbChannel *)NULL));

	std::map<std::string, unsigned int> counts;
	std::set<std::string> used;
	for (std::map<uint64_t, DvbChannel *>::const_iterator it = services.begin();
			it != services.end(); ++it) {
		uint64_t key = it->first;
		unsigned int sid = key & 0xffff, tsid = (key >> 16) & 0xffff, onid = key >> 32;
		DvbChannel *c = it->second;
		std::string id = escapeXmltvId(formatDvbXmltvId(sid, tsid, onid,
				c ? c->name : NULL, c ? c->shortname : NULL, c ? c->providername : NULL));
		if (id.empty()) {
			char fallback[64];
			snprintf(fallback, sizeof(fallback), "%u.%u.dvb.guide", sid, tsid);
			id = fallback;
			log_message(WARNING, "missing XMLTV ID metadata for service %u.%u.%u; using %s",
					sid, tsid, onid, fallback);
		}
		customChannelIds[key] = id;
		++counts[id];
		used.insert(id);
	}

	// Disambiguate collisions, reserving all original IDs first.
	for (std::map<uint64_t, std::string>::iterator it = customChannelIds.begin();
			it != customChannelIds.end(); ++it) {
		if (counts[it->second] <= 1)
			continue;
		uint64_t key = it->first;
		char suffix[64];
		snprintf(suffix, sizeof(suffix), ".%u.%u.%u", (unsigned int)(key & 0xffff),
				(unsigned int)((key >> 16) & 0xffff), (unsigned int)(key >> 32));
		std::string base = it->second + suffix;
		std::string id = base;
		for (unsigned int n = 1; used.count(id); ++n) {
			char extra[32];
			snprintf(extra, sizeof(extra), ".%u", n);
			id = base + extra;
		}
		log_message(WARNING, "duplicate XMLTV ID %s; using %s", it->second.c_str(), id.c_str());
		used.insert(id);
		it->second = id;
	}
}

/*
 * Write Channel Info to xmltv file
 */
void writeChannels(int format) {
	DvbChannel* c;
	const char *xmltvid;
	bool custom = useDvbXmltvFormat();
	if (custom)
		resolveCustomChannelIds();

	for (c = fullChannels; c != NULL; c = c->next) {
		//if (c->IsEpg)
		{
			xmltvid = custom ? customChannelIds[serviceKey(c->Nid, c->Tid, c->Sid)].c_str()
					: dvbxmltvid(c->Sid,c->Tid);
			if (xmltvid != NULL) {
				printf("<channel id=\"%s\">\n", xmltvid);
				printf("\t<!-- number>%d</number -->\n", c->ChannelId);
				printf("\t<!-- provider>%s</provider -->\n", xmlify(c->providername ? c->providername : ""));
				printf("\t<display-name>%s</display-name>\n", xmlify(c->name ? c->name : ""));
				printf("</channel>\n");
			}
		}
	}
	if (custom) {
		for (size_t i = 0; i < pendingProgrammes.size(); ++i) {
			PendingProgramme &p = pendingProgrammes[i];
			writeProgramme(customChannelIds[p.key].c_str(), p.start, p.stop,
					p.descriptors.empty() ? NULL : &p.descriptors[0], p.descriptors.size());
		}
		pendingProgrammes.clear();
		customChannelIds.clear();
	}
}
// vim: foldmethod=marker ts=4 sw=4
