CC = cc
TARGET = ReadCD

SRC_DIR = ../FindIndex/src
MODULE_DIR = $(SRC_DIR)/datamodules

CFLAGS = -Wall -Wextra -std=c11 -pthread
CPPFLAGS = -I$(SRC_DIR) -I$(MODULE_DIR) $(shell mysql_config --cflags)
LDLIBS = -lncurses $(shell mysql_config --libs) \
         $(shell pkg-config --libs icu-uc) -pthread

SOURCES = ReadCD.c \
          $(SRC_DIR)/CommonFiles.c \
          $(SRC_DIR)/RecordLoader.c \
          $(SRC_DIR)/RecordHash.c \
          $(MODULE_DIR)/DataFirstName.c

OBJECTS = $(SOURCES:.c=.o)

$(TARGET): $(OBJECTS)
	$(CC) $(CFLAGS) -o $@ $(OBJECTS) $(LDLIBS)

%.o: %.c
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@

clean:
	rm -f $(TARGET) ReadCD.o \
	      $(SRC_DIR)/CommonFiles.o \
	      $(SRC_DIR)/RecordLoader.o \
	      $(SRC_DIR)/RecordHash.o \
	      $(MODULE_DIR)/DataFirstName.o

.PHONY: clean
