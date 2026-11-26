import serial,time,sys
p=serial.Serial(sys.argv[1],115200,timeout=0.2)
p.dtr=False; p.rts=True; time.sleep(0.2); p.rts=False  # reset into normal boot
end=time.time()+float(sys.argv[2]); out=open(sys.argv[3],'wb')
while time.time()<end:
    d=p.read(4096)
    if d: out.write(d); out.flush()
