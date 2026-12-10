CFLAGS ?= -O2 -Wall -Wextra -std=c11
VC = ../vidcap

host_stream: host_stream.c $(VC)/vidcap.c $(VC)/vidcap.h $(VC)/vstream.c $(VC)/vstream.h
	$(CC) $(CFLAGS) -I$(VC) -o $@ host_stream.c $(VC)/vidcap.c $(VC)/vstream.c -lm

clean:
	rm -f host_stream
