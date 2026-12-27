# python make-data.py <laid-out title> <finished package> <corner movie> <data.zip> [scooby.rpx]
# Gathers what the builder carries: our program and texts, the ticket, and lists (names, sizes, hashes). The high-resolution pictures
# are the texture pack by dogerki. The game itself comes from the player.
import sys, os, re, hashlib, struct, zipfile, zlib
G, W, MOVIE, OUT = sys.argv[1:5]
z = zipfile.ZipFile(OUT, 'w', zipfile.ZIP_DEFLATED, compresslevel=9)
def put(n, b): i = zipfile.ZipInfo(n, (2026, 1, 1, 0, 0, 0)); i.compress_type = zipfile.ZIP_DEFLATED; z.writestr(i, b)
rd = lambda p: open(p, 'rb').read()
rpx = rd(sys.argv[5] if len(sys.argv) > 5 else G + '/code/scooby.rpx')
at, count = struct.unpack('>I', rpx[32:36])[0], struct.unpack('>H', rpx[48:50])[0]
for i in range(count):   # the program must not carry a folder name from the PC it was built on
    _, kind, flags, _, off, size = struct.unpack('>6I', rpx[at + 40*i:at + 40*i + 24]); d = rpx[off:off + size] if kind != 8 else b''
    if flags & 0x08000000: d = zlib.decompress(d[4:])
    found = re.search(rb'[ -~]*[/\\\\]Users[/\\\\][ -~]*', d); assert not found, found.group()
for n in ('app.xml', 'cos.xml', 'glslcompiler.rpl', 'scooby.rpx'): put('title/code/' + n, rpx if n == 'scooby.rpx' else rd(f'{G}/code/{n}'))
for n in ('meta.xml', 'iconTex.tga', 'bootTvTex.tga', 'bootDrcTex.tga', 'bootLogoTex.tga'): put('title/meta/' + n, rd(f'{G}/meta/{n}'))
put('title/meta/bootMovie.h264', rd(MOVIE)); put('title/content/screens.bin', rd(f'{G}/content/screens.bin')); put('title/content/hd.bin', rd(f'{G}/content/hd.bin'))
put('title.tik', rd(W + '/title.tik')); put('title.cert', rd(W + '/title.cert'));
base = G + '/content/Disc/DATA'; rows = []
for r, _, fs in os.walk(base):
    for f in fs: p = os.path.join(r, f); b = rd(p); rows.append(f"{os.path.relpath(p, base).replace(os.sep, '/')}\t{len(b)}\t{hashlib.sha1(b).hexdigest()}")
put('disc-list.txt', '\n'.join(sorted(rows)).encode()); z.close(); print(len(rows), 'disc files listed;', os.path.getsize(OUT) >> 10, 'kB')
