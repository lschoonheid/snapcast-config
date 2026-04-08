BINARY          = source/snapstream
C_SRC           = source/snapstream.c
PLIST_SRC       = source/com.snapcast.snapstream.plist
PLIST_DEST      = $(HOME)/Library/LaunchAgents/com.snapcast.snapstream.plist
SNAPSERVER_CONF      = $(PWD)/source/snapserver.conf
CHANNEL_NAME_FILE    = $(PWD)/source/snapcast_channel_name
CFLAGS               = -O2 -Wall -DSNAPSERVER_CONF=\"$(SNAPSERVER_CONF)\" -DSNAPCAST_CHANNEL_NAME_FILE=\"$(CHANNEL_NAME_FILE)\"
FRAMEWORKS      = -framework CoreAudio -framework CoreFoundation

.PHONY: all build install uninstall

all: build

build: $(BINARY)

$(BINARY): $(C_SRC)
	$(CC) $(CFLAGS) $< -o $@ $(FRAMEWORKS)

install: build $(PLIST_SRC)
	@sed "s|{{BINARY_PATH}}|$(PWD)/$(BINARY)|g" $(PLIST_SRC) > $(PLIST_DEST)
	launchctl load $(PLIST_DEST)
	@echo "Service installed and started."

uninstall:
	-launchctl unload $(PLIST_DEST)
	rm -f $(PLIST_DEST)
	@echo "Service removed."
