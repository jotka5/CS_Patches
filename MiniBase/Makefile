CXX = i686-w64-mingw32-g++
CXXFLAGS = -std=c++14 -O2 -m32 -DWIN32 -D_WINDOWS -D_USRDLL -DLIBRARYTEMPLATE_EXPORTS \
	-Ishim -I. -IValveSDK -Isteam -I../minhook/include -w
LDFLAGS = -shared -static -static-libgcc -static-libstdc++ -Wl,--enable-stdcall-fixup -Wl,--add-stdcall-alias \
	-L../build -lMinHook -lpsapi -lwinmm -luser32 -lgdi32 -lole32 -loleaut32 \
	-ladvapi32 -lshell32 -lcomdlg32 -lwinspool -lodbc32 -luuid

SRCS = main.cpp colorconsole.cpp offset.cpp playerboundsfix.cpp symbolsviewfix.cpp \
	utils.cpp VoicePatch.cpp widescreen.cpp mem/handles.cpp mem/patternscan.cpp

OBJS = $(SRCS:.cpp=.o)
TARGET = MiniBase.asi

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(OBJS) -o $@ $(LDFLAGS) MiniBase.def

%.o: %.cpp
	$(CXX) $(CXXFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(TARGET)

.PHONY: all clean
