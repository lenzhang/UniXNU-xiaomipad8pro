# Tiles of Screen Sharing's "High Performance" mode

A Mac sends a 3840x2160 desktop as four HEVC pictures of 3840x544 (GitHub #71). `tile-444.mp4` is such a tile in Main 4:4:4, which the chip
has no mode for, and `tile-420.mp4` the same in Main 4:2:0, which it decodes. Four pictures each: luma 64, 96, 128 and 160 from top to
bottom, four brighter with every picture. In the first 64 columns Cb is 60 and 200 in turn, which only 4:4:4 can carry. Made for this project:

```sh
for f in 420 444; do
  ffmpeg -nostdin -y -f lavfi -i "color=c=black:size=3840x544:rate=60:duration=0.1,format=yuvj444p,geq=lum='64+floor(Y/136)*32+mod(N\,4)*4':cb='if(lt(X\,64)*mod(X\,2)\,200\,60)':cr='180'" \
    -frames:v 4 -pix_fmt yuvj${f}p -map_metadata -1 -c:v libx265 \
    -x265-params keyint=4:bframes=0:pools=2:frame-threads=1:info=0:qp=10 -tag:v hvc1 -movflags +faststart tile-$f.mp4
done
```
