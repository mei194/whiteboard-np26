CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -g -Wall -Wextra -Wpedantic
GTK_CFLAGS := $(shell pkg-config --cflags gtk+-3.0)
GTK_LIBS   := $(shell pkg-config --libs gtk+-3.0)

SRCS := $(wildcard src/*.cpp)
OBJS := $(SRCS:src/%.cpp=build/%.o)

whiteboard: $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(GTK_LIBS)

build/%.o: src/%.cpp | build
	$(CXX) $(CXXFLAGS) $(GTK_CFLAGS) -Icommon -MMD -MP -c $< -o $@

build:
	mkdir -p build

clean:
	rm -rf build whiteboard

.PHONY: clean
-include $(OBJS:.o=.d)
