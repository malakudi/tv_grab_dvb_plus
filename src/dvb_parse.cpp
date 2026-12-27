
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>
#include <sys/types.h>

#include "libsi/util.h"
#include "libsi/descriptor.h"
#include "libsi/section.h"
#include "dvb_epg.h"
#include "dvb_info.h"
#include "dvb_text.h"
#include "dvb_parse.h"
#include "lookup.h"
#include "chanid.h"
#include "stats.h"
#include "log.h"

char *compactspace(char *s);

// libsi::String::getText() strips DVB character table selectors.
static char *decodeSDTName(SI::String &text)
{
    if (!text.isValid() || text.getLength() <= 0)
        return strdup("");

    char *name = strdup(decode_dvb_text(text.getData().getData(), text.getLength()));

    // Remove DVB formatting control codes after decoding, not UTF-8 bytes.
    unsigned char *src = (unsigned char *) name;
    unsigned char *dst = src;
    while (*src) {
        if (src[0] == 0xc2 && src[1] >= 0x80 && src[1] <= 0x9f) {
            if (src[1] == 0x8a)
                *dst++ = '\n';
            src += 2;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';
    return compactspace(name);
}

void parseSDT(u_char* data, int len, DvbChannel** sdtChannels)
{
    SI::SDT sdt(data, false);
    if (!sdt.CheckCRCAndParse())
        return;

    SI::SDT::Service SiSdtService;
    for (SI::Loop::Iterator it; sdt.serviceLoop.getNext(SiSdtService, it);) {

        unsigned int sid = SiSdtService.getServiceId();
        unsigned int nid = sdt.getOriginalNetworkId();
        unsigned int tid = sdt.getTransportStreamId();

        // A service is identified by its DVB triplet, not its SID alone.
        DvbChannel **link = sdtChannels;
        while (*link && ((*link)->Sid != sid || (*link)->Nid != nid || (*link)->Tid != tid))
            link = &(*link)->next;

        if (*link)
            continue; // Already known; process the remaining services in this section.

        DvbChannel *C = *link = new DvbChannel();
        C->ChannelId = C->Sid = sid;
        C->Nid = nid;
        C->Tid = tid;

        log_message(TRACE, "new channel %d %d %d", C->Nid, C->Tid, C->Sid);

        SI::Descriptor * d;
        for (SI::Loop::Iterator it2; (d = SiSdtService.serviceDescriptors.getNext(it2));) {
            log_message(TRACE, " tag 0x%x", d->getDescriptorTag());
            switch (d->getDescriptorTag()) {
                case SI::ServiceDescriptorTag:
                    {
                        SI::ServiceDescriptor * sd = (SI::ServiceDescriptor *) d;
                        log_message(TRACE, "  type 0x%x", sd->getServiceType());
                        if (C->name == NULL)
                            C->name = decodeSDTName(sd->serviceName);
                        if (C->providername == NULL)
                            C->providername = decodeSDTName(sd->providerName);
                        log_message(DEBUG, "found channel %d %d %d '%s' '%s'", C->Nid, C->Tid, C->Sid, C->name, C->providername);
                    }
                    break;
                case SI::MultilingualServiceNameDescriptorTag:
                    {
                        if (C == NULL)
                            break;
                        SI::MultilingualServiceNameDescriptor * md = (SI::MultilingualServiceNameDescriptor *) d;
                        SI::MultilingualServiceNameDescriptor::Name n;
                        for (SI::Loop::Iterator it2; (md->nameLoop.getNext(n, it2));) {
                            // languageCode char[4]
                            // name String
                            if (strncmp(n.languageCode, "aka", 3) == 0) {
                                if (C->shortname == NULL) {
                                    C->shortname = decodeSDTName(n.name);
                                }
                            } else {
                                if (!C->IsNameUpdated) {
                                    if (C->name) {
                                        free(C->name);
                                        C->name = NULL;
                                    }
                                    C->name = decodeSDTName(n.name);
                                    C->IsNameUpdated = true;
                                }
                            }
                        }
                    }
                    break;
                default:
                    break;
            }
            delete d;
        }
    }
}

