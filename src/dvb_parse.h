#ifndef __DVBPARSE_H__
#define __DVBPARSE_H__

class DvbChannel
{
    public:
        DvbChannel * next;
        unsigned short int ChannelId;
        unsigned short int Nid;
        unsigned short int Tid;
        unsigned short int Sid;
        // Channel and provider names are stored as unescaped UTF-8.
        char * name;
        char * shortname;
        char * providername;
        unsigned int pData;
        unsigned int lenData;
        bool IsFound;
        bool IsEpg;
        bool IsNameUpdated;

        DvbChannel() {
            memset(this, 0, sizeof(DvbChannel));
        }
        ~DvbChannel() {
            if (name)
                free(name);
            if (shortname)
                free(shortname);
            if (providername)
                free(providername);
        }
};

void parseSDT(u_char* data, int len, DvbChannel** channelHead);


#endif

