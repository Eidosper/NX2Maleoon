import sys
from PIL import Image
import numpy as np

d = sys.argv[1]
pids = sys.argv[2].split(',')
for p in pids:
    p3 = p.zfill(3)
    try:
        im = Image.open(d + '\\p' + p3 + '.png').convert('RGBA')
    except Exception:
        print(p3, 'MISSING'); continue
    a = np.array(im); r, g, b = [a[:, :, i].astype(int) for i in range(3)]
    hit = (r > 150) & (g < 60) & (b > 150)
    ys, xs = np.nonzero(hit)
    if len(xs):
        print(p3, im.size, 'magenta', len(xs), 'x %d..%d y %d..%d' % (xs.min(), xs.max(), ys.min(), ys.max()))
    else:
        print(p3, im.size, 'magenta 0')