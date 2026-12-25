CROSS ?= i686-w64-mingw32-
CURL_INCLUDE ?= third_party/curl/include
CC = $(CROSS)gcc
CXX = $(CROSS)g++
WINDRES = $(CROSS)windres
CPPFLAGS += -DUNICODE -D_UNICODE -DNOMINMAX -D_WIN32_WINNT=0x0501 -DWINVER=0x0501 -Ithird_party -DMINIZ_NO_DEFLATE_APIS -DMINIZ_NO_ZLIB_COMPATIBLE_NAMES
CXXFLAGS += -std=c++14 -O2 -Wall -Wextra -MMD -MP
LDFLAGS += -static -municode -mwindows -Wl,--major-os-version,5,--minor-os-version,1,--major-subsystem-version,5,--minor-subsystem-version,1
ifeq ($(ARCH_MSVCRT),1)
CC += -mcrtdll=msvcrt-os
LDFLAGS += -mcrtdll=msvcrt-os -Wl,-u,___ms_vsnprintf
endif
LDLIBS += -lcomctl32 -lcomdlg32 -lshell32 -ladvapi32 -lcrypt32 -lole32 -lgdiplus -lmsimg32 -luxtheme -lshlwapi
objects = obj/main.o obj/server_config.o obj/localization.o obj/description.o obj/md4c.o obj/catalog.o obj/distribution.o obj/miniz.o obj/catalog_cache.o obj/sqlite3.o obj/transport.o obj/shell_pane.o obj/lunacatalog.res.o

.PHONY: all clean
all: bin/LunaCatalog.exe $(foreach locale,ru en uk be kk,bin/LunaCatalog-$(locale).chm)

bin/LunaCatalog-%.chm: help/LunaCatalog-%.chm | bin
ifeq ($(OS),Windows_NT)
	copy /Y "$(subst /,\,$<)" "$(subst /,\,$@)"
else
	cp "$<" "$@"
endif

bin/LunaCatalog.exe: $(objects) | bin
	$(CXX) $(LDFLAGS) -o $@ $^ $(LDLIBS)

obj/transport.o: CPPFLAGS += -I"$(CURL_INCLUDE)"

obj/%.o: src/%.cpp | obj
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c $< -o $@

obj/miniz.o: third_party/miniz/miniz.c third_party/miniz/miniz.h | obj
	$(CC) $(CPPFLAGS) -O2 -c $< -o $@

obj/md4c.o: third_party/md4c.c third_party/md4c.h | obj
	$(CC) $(CPPFLAGS) -O2 -DMD4C_USE_UTF16 -c $< -o $@

obj/sqlite3.o: third_party/sqlite3.c third_party/sqlite3.h | obj
	$(CC) $(CPPFLAGS) -O2 -DSQLITE_OMIT_LOAD_EXTENSION -DSQLITE_DEFAULT_MEMSTATUS=0 -c $< -o $@

obj/lunacatalog.res.o: res/lunacatalog.rc res/lunacatalog.manifest res/settings.h res/version.h res/download-pause.ico res/download-resume.ico res/download-start.ico res/download-history.ico res/toolbar-home.ico res/toolbar-downloads.ico res/app-addons.ico res/menu-flag.bmp res/search-arrow.bmp res/search-arrow-hot.bmp res/rating.png res/account-icons.png res/logo.bmp res/loginpage.png LunaCat.ico | obj
	$(WINDRES) -I res -i $< -o $@

bin obj:
	mkdir -p $@

clean:
	rm -rf obj bin/LunaCatalog.exe

-include $(objects:.o=.d)
