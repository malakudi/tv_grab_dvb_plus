AM_CPPFLAGS = -Wall -I@top_srcdir@/include -g -fpermissive

bin_PROGRAMS = tv_grab_dvb_plus

BUILT_SOURCES = git-version.h
CLEANFILES = git-version.h git-version.h.tmp

# Check HEAD on every build, but only update the header if it changes.
.PHONY: FORCE
git-version.h: FORCE
	@version=; \
	if test -e "$(top_srcdir)/.git" && \
	    commit=$$(git -C "$(top_srcdir)" rev-parse --short=12 --verify HEAD 2>/dev/null); then \
		version="+git.$$commit"; \
	fi; \
	printf '#define GIT_VERSION_SUFFIX "%s"\n' "$$version" > $@.tmp && \
	if cmp -s $@.tmp $@; then rm -f $@.tmp; else mv -f $@.tmp $@; fi

main.$(OBJEXT): git-version.h

tv_grab_dvb_plus_LDADD = ../libsi/libsi.a
tv_grab_dvb_plus_SOURCES = \
	chanid.cpp \
	dvb_epg.cpp \
	dvb_info.cpp \
	dvb_text.cpp \
	dvb_parse.cpp \
	dvb_scan.cpp \
	parse-dvbscan.cpp \
	tuner.cpp \
	filter.cpp \
	freesat_huffman.cpp \
	freesat_tables.cpp \
	freesat_test.cpp \
	sky_epg.cpp \
	log.cpp \
	lookup.cpp \
	main.cpp \
	stats.cpp \
	\
	chanid.h \
	constants.h \
	dvb_epg.h \
	dvb_info.h \
	dvb_text.h \
	dvb_parse.h \
	dvb_scan.h \
	parse-dvbscan.h \
	tuner.h \
	filter.h \
	formats.h \
	freesat_epg.h \
	freesat_huffman.h \
	freesat_tables.h \
	freesat_test.h \
	sky_epg.h \
	log.h \
	lookup.h \
	sitables.h \
	list.h \
	extended_frontend.h \
	stats.h
