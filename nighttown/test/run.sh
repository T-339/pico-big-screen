cd /home/claude/nighttown; g++ -std=c++17 -O2 -w test/desk.cpp -o /tmp/vrt/desk -lEGL -lGLESv2 && /tmp/vrt/desk /tmp/vrt/o.raw "$@" 2>&1 | head -40; python3 - <<'P'
import numpy as np; from PIL import Image
b=np.fromfile('/tmp/vrt/o.raw',np.uint8); W,H=np.frombuffer(b[:8].tobytes(),np.int32); im=b[8:].reshape(-1,H,W,4)[:,::-1,:,:3]; n=len(im); c=2 if n>1 else 1; r=(n+c-1)//c; o=np.zeros((r*H,c*W,3),np.uint8)
for i in range(n): o[i//c*H:(i//c+1)*H,i%c*W:(i%c+1)*W]=im[i]
Image.fromarray(o).save('/tmp/vrt/o.png')
P
