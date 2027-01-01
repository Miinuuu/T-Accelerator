CXX ?= g++
XILINX_XRT ?= /opt/xilinx/xrt
CXXFLAGS ?= -std=c++17 -O3 -Wall -Wextra -Werror
CPPFLAGS += -I$(XILINX_XRT)/include
LDFLAGS  += -L$(XILINX_XRT)/lib -Wl,-rpath,$(XILINX_XRT)/lib
LDLIBS   += -lxrt_coreutil -pthread

.PHONY: all clean

all: t_accel_runner t_accel_fi

t_accel_runner: t_accel_runner.cpp
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@

t_accel_fi: t_accel_fi.cpp
	$(CXX) $(CXXFLAGS) $(CPPFLAGS) $< $(LDFLAGS) $(LDLIBS) -o $@

clean:
	rm -f t_accel_runner t_accel_fi
