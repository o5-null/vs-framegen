
import sys
sys.path.insert(0,"E:/code/dlssg-vfi/vk-interop")
from pngdiff import load
w,h,bpp,A = load(sys.argv[1]); _,_,_,B = load(sys.argv[2])
stride=w*bpp
GX,GY=8,6
print("block mean |diff| (0-255) and mean of shot / ref:")
for gy in range(GY):
    row=[]
    for gx in range(GX):
        x0,x1=gx*w//GX,(gx+1)*w//GX
        y0,y1=gy*h//GY,(gy+1)*h//GY
        s=n=0; ma=mb=0
        for y in range(y0,y1,8):
            for x in range(x0,x1,16):
                i=y*stride+x*bpp
                s+=abs(A[i]-B[i]); ma+=A[i]; mb+=B[i]; n+=1
        row.append("%3d[%3d/%3d]"%(s/n, ma/n, mb/n))
    print(" ".join(row))
