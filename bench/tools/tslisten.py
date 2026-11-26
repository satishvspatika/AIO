import serial,time,sys
p=serial.Serial(sys.argv[1],115200,timeout=0.05)
p.dtr=False; p.rts=False; time.sleep(0.3)
p.reset_input_buffer()
t0=time.time(); p.rts=True; time.sleep(0.15); p.rts=False   # one EN pulse
buf=b''; end=t0+float(sys.argv[2])
while time.time()<end:
    d=p.read(4096)
    if not d: continue
    buf+=d
    while b'\n' in buf:
        line,buf=buf.split(b'\n',1)
        s=line.decode('ascii','replace').strip()
        if any(k in s for k in ('rst:','[BOOT] Unit','Pre-powering','Powering On','HELLO','SPIFFS mounted','[PWR]')):
            print(f"{time.time()-t0:7.2f}s {s[:100]}")
