# Pipe-Streamer

Pipe-Streamer is a single file, standalone, basic HTTP server for Linux, which streams its `stdin` standard input to connected HTTP clients on the fly, with virtually no latency, even on low powered devices.  

You may for example use it to stream video and/or audio captures from an USB or MIPI camera and microphone, without the need of VLC.  
You may stream any kind of data you want: Pipe-Streamer just transmits `stdin` data as is, making no intepretation of it.  

Basic HTTP authentication is supported. However, it doesn't encrypt anything on its own.  


## License

Pipe-Streamer is licensed under GNU GVLv3 license.  


## MPEG-TS video HTTP streaming examples

The `MPEG-TS` encapsulation format is well suited for continuous video streaming, making clients quickly able to display received pictures when connecting in the middle of a stream.  
The video stream, however, should be created with FFmpeg or a similar tool of your choice, before being piped to Pipe-Streamer (which is just going to make it available through HTTP).  

To stream an USB camera from a Raspberry Pi 1 to 4 (using `h264_v4l2m2m` hardware encoder):  
```
ffmpeg -f v4l2 -input_format yuyv422 -video_size 1280x800 -i /dev/video0 -codec:v h264_v4l2m2m -f mpegts - | \
./pipe-streamer
```

To stream an USB camera using `libx264` software encoding:  
```
ffmpeg -f v4l2 -input_format yuyv422 -video_size 1280x800 -i /dev/video0 -codec:v libx264 -tune zerolatency -f mpegts - | \
./pipe-streamer
```

To stream from a MIPI-CSI camera connected to a Raspberry Pi 1 to 4 (adding missing encapsulation from rpicam-vid, keeping the hardware encoding untouched):  
```
rpicam-vid --nopreview --camera 0 --timeout 0 --width 1920 --height 1080 --framerate 16 --output - | \
ffmpeg -hide_banner -loglevel error -r 16 -i pipe:0 -codec copy -f mpegts - | \
./pipe-streamer
```


## Announced VS actual famerate

Although Pipe-Streamer isn't limited to video streaming, and isn't event affected by any erroneous framerate, a video player used for continuous display of the real-time video HTTP stream may introduce a growing delay if reading too slow, or get repeated freezes if reading too fast. As Pipe-Streamer is well suited for video streaming, small explanations about framerate correctness may be appropriate here.  


### Actual framerate identification and correction

When recording an MPEG-TS video HTTP stream for 1800 seconds, the resulting video file should be 1800 seconds long when launched into a video player, or checked with `ffprobe`.  

```
curl --max-time 1800 "http://127.0.0.1:8080" > test.m2t
ffprobe test.m2t
```
Having 1805 seconds of video playback at 16 FPS after 1800 seconds of stream recording, means the real framerate is indeed 16 × (1805/1800) = ~16.044 FPS, which can also be written (1805×16)/1800 = 28880/1800.  

When FFmpeg is used to process an unencapsulated stream, the `-r FRAMERATE` option can be used to set the corrected announced playback framerate. The `FRAMERATE` value can be `28880/1800` for example.  
You may also use `-use_wallclock_as_timestamps 1` instead, however it may introduce some jitter as presentation timestamps (PTS) are defined by FFmpeg based on measured video frames arrival times.  


## Complete Audio/Video streaming example on Raspberry Pi 4 with IMX219 camera and USB microphone
```
RPICAM_VID_PARAMS="--nopreview --camera 0 --timeout 0 --width 1640 --height 1232 --framerate 20 --tuning-file /usr/share/libcamera/ipa/rpi/vc4/imx219_noir.json --bitrate 500000 --inline --flush --output -"

FFMPEG_COMMON_PARAMS="-hide_banner -loglevel error"
FFMPEG_VIDEO_INPUT="-i pipe:0"
FFMPEG_AUDIO_INPUT="-f alsa -channels 1 -channel_layout mono -i hw:1,0"
FFMPEG_VIDEO_PROCESSING="-codec:v copy"
FFMPEG_AUDIO_PROCESSING="-codec:a libopus -b:a 64k -ar 48000 -sample_fmt s16"

# Video capture using rpicam-vid in unencapsulated h264, then, adding video encapsulation, then adding audio capture, then transmitting to pipe-streamer
rpicam-vid $RPICAM_VID_PARAMS | \
ffmpeg $FFMPEG_COMMON_PARAMS -use_wallclock_as_timestamps 1 $FFMPEG_VIDEO_INPUT $FFMPEG_VIDEO_PROCESSING -f mpegts - | \
ffmpeg $FFMPEG_COMMON_PARAMS $FFMPEG_AUDIO_INPUT $FFMPEG_VIDEO_INPUT $FFMPEG_AUDIO_PROCESSING $FFMPEG_VIDEO_PROCESSING -f mpegts - | \
./pipe-streamer
```


## Build

`g++ pipe-streamer.cpp -o pipe-streamer`


## Launch parameters

Available options:  

```
-p PORT_NUMBER (TCP/IP listen port number for incoming HTTP connections)
--port=PORT_NUMBER

-a BASE_64_BASIC_HTTP_AUTH_STRING
--auth=BASE_64_BASIC_HTTP_AUTH_STRING
```

The HTTP base64 basic authorization string is empty by default.  
To ask connecting HTTP clients for an USERNAME and PASSWORD, you can use the following command to create the base64 expected authorization string of your choice:  
```
echo -n "USERNAME:PASSWORD" | base64
```
Please be aware that base64 isn't encryption. You can reverse base64 encoding using the following example:  
```
echo -n "VVNFUk5BTUU6UEFTU1dPUkQ=" | base64 -d
```

## Basic example of keyboard input plaintext transmission

This example runs an instance of Pipe-Streamer, to which standard input is user keyboard input. Listening on TCP/IP port 1664, and asks HTTP clients for credentials:  
```
./pipe-streamer --port=1664 --auth=VVNFUk5BTUU6UEFTU1dPUkQ=
```

The following `curl` command connects to Pipe-Streamer using HTTP, providing expected credentials, and directly prints the received data into the console:  
```
curl "http://USERNAME:PASSWORD@127.0.0.1:1664"
```
