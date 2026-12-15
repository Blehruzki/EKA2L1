# like.py <shot> <ref>: how alike two half-size screenshots are in the game's picture (the menu's band, x 90-360,
# y 120-250 of 450x310): the mean absolute difference per channel, 0..255; under ~20 is the same screen
import sys
from PIL import Image
a = Image.open(sys.argv[1]).convert('RGB').crop((90, 120, 360, 250))
b = Image.open(sys.argv[2]).convert('RGB').crop((90, 120, 360, 250))
pa, pb = a.load(), b.load(); w, h = a.size; s = 0
for y in range(0, h, 2):
    for x in range(0, w, 2):
        s += sum(abs(pa[x, y][i] - pb[x, y][i]) for i in range(3))
print(int(s / ((w // 2) * (h // 2) * 3)))
