TARGET = lens-bells
TYPE = ps-exe

SRCS = \
lens-bells.cpp \

ifeq ($(UNATTENDED),true)
CPPFLAGS += -DUNATTENDED
endif
CXXFLAGS = -std=c++20 -Wall

include ../psyqo/psyqo.mk
