import serial,time,sys
# Timestamped serial log. 115200 baud carries at most ~11.5 KB/s: a second with more than
# that is the macOS FTDI driver replaying old data, and is dropped (noted once a minute).
port,secs,out=sys.argv[1],float(sys.argv[2]),sys.argv[3]
end=time.time()+secs; f=open(out,'a',buffering=1)
def w(s): f.write(time.strftime('%H:%M:%S ')+s+'\n')
buf=b''; sec_start=time.time(); sec_bytes=0; sec_data=b''; last_note=0; dropped=0
while time.time()<end:
    try:
        p=serial.Serial(port,115200,timeout=0.1)
        while time.time()<end:
            d=p.read(4096)
            sec_bytes+=len(d); sec_data+=d
            if time.time()-sec_start>=1.0:
                if sec_bytes>13000:
                    dropped+=sec_bytes
                    if time.time()-last_note>60:
                        w(f'[recorder] driver replay: {dropped} bytes dropped'); last_note=time.time(); dropped=0
                else:
                    buf+=sec_data
                    while b'\n' in buf:
                        line,buf=buf.split(b'\n',1)
                        w(line.decode('ascii','replace').rstrip('\r'))
                sec_start=time.time(); sec_bytes=0; sec_data=b''
    except Exception as e:
        w(f'[recorder] port error: {e}'); time.sleep(5)
