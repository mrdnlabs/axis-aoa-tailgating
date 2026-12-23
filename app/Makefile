PROG    = aoa_entryverify
SRCS    = main.c \
          config.c \
          settings.c \
          json_util.c \
          validate.c \
          token_manager.c \
          event_subscriber.c \
          event_publisher.c \
          input_trigger.c \
          alarm_handler.c \
          web_server.c \
          civetweb.c

PKGS    = glib-2.0

CFLAGS  += $(shell PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config --cflags $(PKGS))
# CivetWeb features are tested with #if defined(...), so "-DUSE_WEBSOCKET=0"
# would ENABLE websockets; leave USE_* undefined to keep them compiled out.
# Hardening (stack protector, _FORTIFY_SOURCE=2, -z relro,now) comes from the
# SDK's environment-setup CC/LDFLAGS.
CFLAGS  += -DNO_SSL=1 -DNO_CGI=1 -DNO_FILES=1
CFLAGS  += -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare
CFLAGS  += -D_GNU_SOURCE

LDFLAGS += $(shell PKG_CONFIG_PATH=$(PKG_CONFIG_PATH) pkg-config --libs $(PKGS))
LDFLAGS += -laxevent -laxparameter -lpthread -lm -lcurl

OBJS    = $(SRCS:.c=.o)

.PHONY: all clean

all: $(PROG)

$(PROG): $(OBJS)
	$(CC) $(OBJS) $(LDFLAGS) -o $@

%.o: %.c
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	$(RM) $(PROG) $(OBJS)
