"""Record MozaVI / GTAMOZA telemetry: listen on UDP 127.0.0.1:29755 and append each packet to a .jsonl file.

usage: python -I listen.py <out.jsonl> [seconds]
"""
import socket
import sys
import time

out, secs = sys.argv[1], float(sys.argv[2]) if len(sys.argv) > 2 else 600
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(('127.0.0.1', 29755))
s.settimeout(1.0)
end = time.time() + secs
n = 0
with open(out, 'a', encoding='utf-8') as f:
    while time.time() < end:
        try:
            data, _ = s.recvfrom(4096)
        except socket.timeout:
            continue
        f.write(data.decode('utf-8', 'replace') + '\n')
        n += 1
        if n % 60 == 0:
            f.flush()
print(n, 'packets')
