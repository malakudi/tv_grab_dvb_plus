/*
 * dvbtext.c
 *
 * Routines to handle encoding, be it character encoding or xml.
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

#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <iconv.h>
#include <errno.h>
#include <unistd.h>
#include <sys/types.h>

#include "dvb_text.h"
#include "freesat_huffman.h"
#include "log.h"

#define MAX 1024

static char buf[MAX * 6]; /* UTF-8 needs up to 6 bytes */
static char result[MAX * 6]; /* xml-ification needs up to 6 bytes */

static int encoding_default(char *t, const void **s, const char *d) {
	snprintf(t, 16, "%s", iso6937_encoding);
	return 0;
}
static int encoding_fixed(char *t, const void **s, const char *d) {
	strncpy(t, d, 16);
	*(const char **)s += 1;
	return 0;
}
static int encoding_freesat(char *t, const void **s, const char *d) {
	strncpy(t, d, 16);
	return 0;
}
static int encoding_variable(char *t, const void **s, const char *d) {
	int i = ((unsigned char) (*(const char **)s)[1] << 8) + (unsigned char) (*(const char **)s)[2];
	snprintf(t, 16, d, i);
	*(const char **)s += 3;
	return 0;
}
static int encoding_reserved(char *t, const void **s, const char *d) {
	log_message(WARNING, "reserved encoding: %02x", (*(const char **)s)[0]);
	return 1;
}
static const struct encoding {
	int (*handler)(char *t, const void **s, const char *d);
	const char *data;
} encoding[256] = {
	/*[0x00] =*/ {encoding_reserved, NULL},
	/*[0x01] =*/ {encoding_fixed, "ISO-8859-5"},
	/*[0x02] =*/ {encoding_fixed, "ISO-8859-6"},
	/*[0x03] =*/ {encoding_fixed, "ISO-8859-7"},
	/*[0x04] =*/ {encoding_fixed, "ISO-8859-8"},
	/*[0x05] =*/ {encoding_fixed, "ISO-8859-9"},
	/*[0x06] =*/ {encoding_fixed, "ISO-8859-10"},
	/*[0x07] =*/ {encoding_fixed, "ISO-8859-11"},
	/*[0x08] =*/ {encoding_fixed, "ISO-8859-12"},
	/*[0x09] =*/ {encoding_fixed, "ISO-8859-13"},
	/*[0x0A] =*/ {encoding_fixed, "ISO-8859-14"},
	/*[0x0B] =*/ {encoding_fixed, "ISO-8859-15"},
	/*[0x0C] =*/ {encoding_reserved, NULL},
	/*[0x0D] =*/ {encoding_reserved, NULL},
	/*[0x0E] =*/ {encoding_reserved, NULL},
	/*[0x0F] =*/ {encoding_reserved, NULL},
	/*[0x10] =*/ {encoding_variable, "ISO-8859-%d"},
	/*[0x11] =*/ {encoding_fixed, "ISO-10646/UCS2"}, // FIXME: UCS-2 LE/BE ???
	/*[0x12] =*/ {encoding_fixed, "KSC_5601"},       // TODO needs newer iconv
	/*[0x13] =*/ {encoding_fixed, "GB_2312-80"},
	/*[0x14] =*/ {encoding_fixed, "BIG5"},
	/*[0x15] =*/ {encoding_fixed, "ISO-10646/UTF8"},
	/*[0x16] =*/ {encoding_reserved, NULL},
	/*[0x17] =*/ {encoding_reserved, NULL},
	/*[0x18] =*/ {encoding_reserved, NULL},
	/*[0x19] =*/ {encoding_reserved, NULL},
	/*[0x1A] =*/ {encoding_reserved, NULL},
	/*[0x1B] =*/ {encoding_reserved, NULL},
	/*[0x1C] =*/ {encoding_reserved, NULL},
	/*[0x1D] =*/ {encoding_reserved, NULL},
	/*[0x1E] =*/ {encoding_reserved, NULL},
	/*[0x1F] =*/ {encoding_freesat, "ISO-10646/UTF8"},
	/*[0x20 ... 0xFF] = {encoding_default, NULL},*/
};

/*
 * Decode a length-delimited DVB string to UTF-8 without XML escaping.
 * SDT names must retain their encoding selectors and may contain zero bytes.
 */
const char *decode_dvb_text(const void *data, size_t len) {
	if (!data || len == 0)
		return "";

	const void *s = data;
	unsigned char selector = ((const unsigned char *) data)[0];
	char charset[16];
	unsigned char *uncompressed = NULL;

	if (selector == 0x1f) {
		if (len < 2)
			return "";
		uncompressed = freesat_huffman_to_string((u_char *) data, len);
		if (!uncompressed)
			return "";
		s = uncompressed;
		len = strlen((const char *) s);
		strcpy(charset, "UTF-8");
	} else if (selector < 0x1f) {
		if (selector == 0x10 && len < 3) {
			log_message(WARNING, "truncated DVB text encoding selector");
			return "";
		}
		if (encoding[selector].handler(charset, &s, encoding[selector].data))
			return "";
		len -= (const char *) s - (const char *) data;
		if (selector == 0x11)
			strcpy(charset, "UCS-2BE");
	} else {
		encoding_default(charset, &s, NULL);
	}

	iconv_t decoder = iconv_open("UTF-8", charset);
	if (decoder == (iconv_t) -1) {
		log_message(WARNING, "unsupported DVB text encoding %s: %s", charset, strerror(errno));
		free(uncompressed);
		return "";
	}

	char *inbuf = (char *) s;
	char *outbuf = buf;
	// Limit decoded names so that subsequent XML escaping also fits.
	size_t outbytesleft = MAX - 1;
	if (iconv(decoder, &inbuf, &len, &outbuf, &outbytesleft) == (size_t) -1)
		log_message(WARNING, "DVB text conversion failed (%s): %s", charset, strerror(errno));
	*outbuf = '\0';
	iconv_close(decoder);
	free(uncompressed);
	return buf;
}

static char cs_old[16];
static iconv_t cd;

/*
 * Convert the DVB text in the string passed in.
 * If the buffer is Freesat huffman encoded, then decode that.
 * Text is converted to UTF-8 and XML entities are encoded.
 */
const char *convert_text(const void *s, DvbTextEncoding *inherited) {
	char cs_new[16];
	size_t ret;

	if (!s) return NULL;
	int i = (int) (unsigned char) ((const char *)s)[0];
	if (i < 0x1F) {
		if (encoding[i].handler(cs_new, &s, encoding[i].data))
			return "";
	} else if (i >= 0x20 && inherited && inherited->name[0]) {
		// Some broadcasters omit the selector on continuation fragments.
		strncpy(cs_new, inherited->name, sizeof(cs_new));
	} else {
		if (encoding_default(cs_new, &s, NULL))
			return "";
	}
	if (i == 0x1F) {
		s = (char *) freesat_huffman_to_string((unsigned char *) s, strlen((const char *)s));
	}
	if (strncmp(cs_old, cs_new, 16)) {
		if (cd) {
			iconv_close(cd);
			cd = NULL;
		} // if
		cd = iconv_open("UTF-8", cs_new);
		if (cd == (iconv_t) - 1) {
			log_message(ERROR, "iconv_open() failed: %s", strerror(errno));
			exit(1);
		} // if
		strncpy(cs_old, cs_new, 16);
	} // if

	// Remember explicit character-set selectors only in the caller's context.
	if (inherited && i < 0x1F)
		strncpy(inherited->name, cs_new, sizeof(inherited->name));
	else if (inherited && i == 0x1F)
		inherited->name[0] = '\0'; // Freesat compression is not an inherited encoding.

	char *inbuf = (char *) s;
	size_t inbytesleft = strlen((const char *)s);
	char *outbuf = (char *) buf;
	size_t outbytesleft = sizeof(buf);
	ret = iconv(cd, &inbuf, &inbytesleft, &outbuf, &outbytesleft);
	*outbuf = 0;
	// FIXME: handle errors
	return xmlify(buf);
}

/*
 * Quote the xml entities in the string passed in.
 * Return a string with XML entities encoded.
 *
 * Fortunately, '&<> are single byte character sequences in UTF-8 and no other
 * character will have a UTF-8 sequence containing these patterns.
 * Because the MSB is set in all multi-byte sequences, we can simply scan for
 * '&<> and don't have to parse UTF-8 sequences.
 */
char *xmlify(const char *s) {

	char *outbuf = (char *) (s + strlen(s));
	char *b = (char *) s, *r = result;
	for (; b < outbuf; b++)
		switch ((unsigned char) *b) {
		case '"':
			*r++ = '&';
			*r++ = 'q';
			*r++ = 'u';
			*r++ = 'o';
			*r++ = 't';
			*r++ = ';';
			break;
		case '&':
			*r++ = '&';
			*r++ = 'a';
			*r++ = 'm';
			*r++ = 'p';
			*r++ = ';';
			break;
		case '<':
			*r++ = '&';
			*r++ = 'l';
			*r++ = 't';
			*r++ = ';';
			break;
		case '>':
			*r++ = '&';
			*r++ = 'g';
			*r++ = 't';
			*r++ = ';';
			break;
		case 0x000D:
			break;
		case 0x0013:
			*r++ = '-';
			break;
		case 0x0018:
		case 0x0019:
			*r++ = '&';
			*r++ = 'a';
			*r++ = 'p';
			*r++ = 'o';
			*r++ = 's';
			*r++ = ';';
			break;
		case 0x001C:
		case 0x001D:
			*r++ = '&';
			*r++ = 'q';
			*r++ = 'u';
			*r++ = 'o';
			*r++ = 't';
			*r++ = ';';
			break;
		case 0x0000 ... 0x0008:
		case 0x000B ... 0x000C:
		case 0x000E ... 0x0012:
		case 0x0014 ... 0x0017:
		case 0x001A ... 0x001B:
		case 0x001E ... 0x001F:
		case 0x007F:
			log_message(ERROR, "forbidden char: %02x in %s", *b, s);
			break;
		default:
			*r++ = *b;
			break;
		}

	*r = '\0';
	return result;
}
