"""Host-only MAS arithmetic oracle for the supplied A sidecar.

Not a camera algorithm or firmware dependency. Check real scalar Bayer counts
after legacy BLC/LSC/BPC, including quantization and reflected borders; never
derive populations from qualified AWB cells or AEC zones.
"""
from array import array

def validate(raw12, mesh, zones):
    width, height = 2686, 1518
    def axis(d, n):
        nodes = [k*(d-1)//(n-1) for k in range(n)]
        result, cell = [], 0
        for x in range(d):
            while cell < n-2 and x >= nodes[cell+1]:
                cell += 1
            span = nodes[cell+1]-nodes[cell]
            result.append((cell, ((x-nodes[cell])*65536+span//2)//span))
        return result
    def srnd16(v):
        return (1 if v >= 0 else -1)*((abs(v)+32768)//65536)
    xx, yy = axis(width, 17), axis(height, 9)
    corrected = array("H", [0]) * (width*height)
    for y in range(height):
        iy, wy = yy[y]
        for x in range(width):
            ix, wx = xx[x]
            c = (y % 2)*2+x % 2  # Formatter normalizes CROP to RGGB.
            i = (iy*17+ix)*4+c
            top = mesh[i]+srnd16(wx*(mesh[i+4]-mesh[i]))
            bottom = mesh[i+68]+srnd16(wx*(mesh[i+72]-mesh[i+68]))
            gain = top+srnd16(wy*(bottom-top))
            value = raw12[(y+1)*2688+x+1]
            blc = min(4095, (max(0, value-256)*0x11112+32768)//65536)
            corrected[y*width+x] = min(4095, (blc*gain+131072)//262144)
    def reflect(x, n):
        return -x if x < 0 else 2*n-2-x if x >= n else x
    mismatches = []
    for k, z in enumerate(zones):
        x0, x1 = 2*((k % 16)*1343//16), 2*((k % 16+1)*1343//16)
        y0, y1 = 2*((k//16)*759//16), 2*((k//16+1)*759//16)
        ue = oe = 0
        for y in range(y0, y1):
            ym, yp, yc = reflect(y-2, height)*width, reflect(y+2, height)*width, y*width
            for x in range(x0, x1):
                xm, xp = reflect(x-2, width), reflect(x+2, width)
                taps = (corrected[ym+xm], corrected[ym+x], corrected[ym+xp],
                        corrected[yc+xm], corrected[yc+xp],
                        corrected[yp+xm], corrected[yp+x], corrected[yp+xp])
                average = sum(taps)//8
                value = corrected[yc+x]
                if abs(value-average) > max(402, (77*(max(taps)-min(taps))+128)//256):
                    value = average
                ue += value < 272
                oe += value > 3744
        if (ue, oe) != (z["ue_count"], z["oe_count"]):
            mismatches.append(k)
    if mismatches:
        raise ValueError(f"AWB sidecar incompatible in {len(mismatches)}/256 ROIs: {mismatches}")
    print("A sidecar: 256/256 scalar UE/OE populations match MAS BLC/LSC/BPC oracle")
