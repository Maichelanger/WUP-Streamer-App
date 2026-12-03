#!/usr/bin/env python3
"""Watch the GamePad's own log (UDP 28803, one line every 5 s while streaming) and show what changed in each interval.

    python3 tools/padwatch.py

Counters are cumulative per stream. A keyframe restarts the pad's decoder (the visible roll), so when the picture
glitches, look at which counter moved in that interval:
  lost / resent  Wi-Fi dropped packets (resent = asked for again; lost = given up, then a keyframe)
  stalls         the decoder ran dry (the PC's frame came late): a keyframe
  full           the decoder ring overflowed: a keyframe
  gap-ms         longest pause in the pad's own loop in that interval (large = the pad itself hiccuped)
The camera counters of WUP Stream 2 are not shown."""
import re, socket, time
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(('', 28803))
prev = None
print('waiting for the pad (start a stream)...')
while True:
    l = s.recvfrom(2048)[0].decode('utf-8', 'replace')
    if not l.startswith('frames'): continue
    d = dict(zip(re.findall(r'([a-z-]+) \d+', l), map(int, re.findall(r' (\d+)', l))))
    if prev is None or d['frames'] < prev['frames']: prev = {k: 0 for k in d}      # a new stream
    dl = {k: d.get(k, 0) - prev.get(k, 0) for k in ('keyframes', 'lost', 'resent', 'stalls', 'full')}
    flag = '  <-- glitch likely' if dl['keyframes'] > (1 if prev['frames'] == 0 else 0) else ''
    q = '  queue-kb %d' % d['queue-kb'] if 'queue-kb' in d else ''          # (only the older pad app logs it)
    print('%s  +keyframes %d  +lost %d  +resent %d  +stalls %d  +full %d  gap-ms %d%s%s' % (
          time.strftime('%H:%M:%S'), dl['keyframes'], dl['lost'], dl['resent'], dl['stalls'], dl['full'], d.get('gap-ms', 0), q, flag))
    prev = d
