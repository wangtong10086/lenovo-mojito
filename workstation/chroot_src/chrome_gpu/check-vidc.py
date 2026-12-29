#!/usr/bin/python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise the installed FFmpeg and compare decoded NV12 frames against software."""
import json
import os
import re
import subprocess
import sys
import time

DEVICE = '/dev/video32'


def ff(*args, require_scale=False, depth=None, direct=None):
    env = dict(os.environ, MOJITO_VA_DEBUG='2' if require_scale else '1')
    if depth is not None:
        env['MOJITO_VA_ENCODE_DEPTH'] = str(depth)
    if require_scale:
        env['MOJITO_VA_VK_SCALE'] = '1'
    p = subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-filter_threads', '2', *args],
                       capture_output=True, env=env, timeout=70, check=False)
    if p.returncode:
        sys.stderr.buffer.write(p.stderr[-2500:])
        p.check_returncode()
    if '-hwaccel' in args:
        stats = re.findall(rb'direct_hits=(\d+) fallback_copies=(\d+)', p.stderr)
        if not stats or not sum(int(a) + int(b) for a, b in stats):
            raise RuntimeError('missing hardware decoder evidence')
        if direct is not None and (sum(int(a) for a, _ in stats) != direct or any(int(b) for _, b in stats)):
            raise RuntimeError(f'expected {direct} direct frames, got {stats}')
    if any(arg in ('h264_vaapi', 'hevc_vaapi') for arg in args):
        stats = re.findall(rb'iris3_enc_destroy \w+ frames=(\d+) repacked=(\d+)', p.stderr)
        if b'iris3_enc_create ok:' not in p.stderr or not stats or not sum(int(a) for a, _ in stats):
            raise RuntimeError('missing hardware encoder evidence')
        if any(int(b) for _, b in stats):
            raise RuntimeError('aligned NV12 input was unexpectedly repacked')
        if depth is not None and (f'encoder queue high water {depth}'.encode() not in p.stderr
                                  or sum(int(a) for a, _ in stats) != direct):
            raise RuntimeError(f'encoder queue depth {depth} or frame count mismatch: {p.stderr[-600:]!r}')
    if require_scale and b'VPP Vulkan scale ' not in p.stderr:
        raise RuntimeError('missing Vulkan scale submission')
    return p.stdout


def decode(path, hardware, *, fmt='nv12', pre=(), scale='', gpu=False):
    flags = ['-hwaccel', 'vaapi', '-hwaccel_output_format', 'vaapi'] if hardware else []
    filt = (scale + ',' if scale else '') + ('hwdownload,' if hardware else '') + 'format=' + fmt
    lines = ff(*pre, *flags, '-i', path, '-vf', filt, '-f', 'framemd5', '-', require_scale=gpu)
    return [line.split(',')[-1].strip() for line in lines.decode().splitlines() if not line.startswith('#')]


def bframes():
    options = ['-f', 'lavfi', '-i']
    encoder = ['-c:v', 'libx264', '-preset', 'veryfast', '-threads', '2', '-g', '30', '-bf', '3']
    ff(*options, 'testsrc2=size=960x540:rate=30', '-frames:v', '90', *encoder, 'b.mp4')
    for flags in [(), ('-ss', '1.53'), ('-stream_loop', '1')]:
        sw = decode('b.mp4', False, pre=flags)
        if not sw or decode('b.mp4', True, pre=flags) != sw:
            raise ValueError(f'H.264 reorder/seek/loop mismatch {flags}')
    ff('-i', 'b.mp4', '-c:v', 'copy', '-f', 'h264', 'b.264')
    ff(*options, 'testsrc2=size=640x360:rate=30', '-frames:v', '30', *encoder, '-f', 'h264', 'c.264')
    def scaled(name):
        return decode(name, True, pre=('-f', 'h264'), scale='scale_vaapi=w=480:h=270:format=nv12', gpu=True)
    a, b = scaled('b.264'), scaled('c.264')
    if len(a) != 90 or len(b) != 30 or scaled('concat:b.264|c.264|b.264') != a + b + a:
        raise ValueError('hardware resolution change or Vulkan VPP mismatch')
    print('H.264 B-frames, seek, loop and 210-frame resolution change + Vulkan scale PASS', flush=True)


def ten_bit():
    for codec in ['libx265', 'libvpx-vp9', 'libaom-av1']:
        params = (['-preset', 'ultrafast', '-x265-params',
                   'pools=2:frame-threads=2:bframes=3:keyint=12:log-level=error']
                  if codec == 'libx265' else ['-row-mt', '1', '-cpu-used', '8', '-g', '12'])
        ff('-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30,format=yuv420p10le',
           '-frames:v', '28', '-c:v', codec, '-threads', '2', *params, '-y', 'ten.mkv')
        sw = decode('ten.mkv', False, fmt='p010le')
        if len(sw) != 28 or decode('ten.mkv', True, fmt='p010le') != sw:
            raise ValueError(f'{codec}: incorrect P010 decode')
        if codec == 'libx265':
            scaled = decode('ten.mkv', True, fmt='p010le', scale='scale_vaapi=w=640:h=360:format=p010')
            if scaled != sw:
                raise ValueError('P010 VPP changed samples')
        print(codec, '10-bit P010 match', len(sw), flush=True)


def elementary():
    # A container can mask missing SPS cropping and timing. Feed the elementary
    # stream directly to the hardware decoder and forward VA surfaces to HEVC.
    ff('-vaapi_device', DEVICE, '-f', 'lavfi', '-i', 'testsrc2=size=1920x1080:rate=60',
       '-frames:v', '60', '-vf', 'format=nv12,hwupload', '-c:v', 'h264_vaapi',
       '-bf', '0', '-g', '20', '-b:v', '8M', '-y', 'source.h264')
    # Raw AVC r_frame_rate may report field frequency. Check the VUI-derived
    # packet duration for every frame, including those after another IDR.
    data = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries',
                                               'stream=width,height:packet=duration_time',
                                               '-of', 'json', 'source.h264'], timeout=10))
    info = data['streams'][0]
    if ((info['width'], info['height']) != (1920, 1080) or len(data['packets']) != 60
            or any(abs(float(p['duration_time']) - 1 / 60) > 2e-6 for p in data['packets'])):
        raise ValueError('H.264 elementary stream lost SPS cropping or timing')
    ff('-hwaccel', 'vaapi', '-hwaccel_device', DEVICE, '-hwaccel_output_format', 'vaapi',
       '-i', 'source.h264', '-c:v', 'hevc_vaapi', '-bf', '0', '-b:v', '8M', '-y', 'transcode.mp4')
    result = decode('transcode.mp4', True)
    if len(result) != 60 or result != decode('transcode.mp4', False):
        raise ValueError('H.264 to HEVC frame mismatch')
    print('H.264 SPS and 60-frame VA surface transcode PASS', flush=True)


def check_frames(video, expected, count):
    # Only the parameter set selected by each slice determines these fields.
    frames = json.loads(subprocess.check_output(
        ['ffprobe', '-v', 'error', '-show_entries', 'frame=' + ','.join(expected),
         '-of', 'json', video], timeout=15))['frames']
    if len(frames) != count or any(not expected.items() <= f.items() for f in frames):
        raise ValueError(f'{video} wrong VUI, expected {expected}, first {frames[:1]}')


def containers(codec):
    # Muxers can prepend their global headers immediately before an IDR.
    # In-band parameter sets still have to describe the following slices.
    for container, standard, sar in (('mp4', 'smpte170m', '4/3'), ('mkv', 'bt709', '59/43'),
                                     ('ts', 'bt709', '12/11')):
        path = 'remux.' + container
        raw = 'annex-b.' + codec
        ff('-init_hw_device', 'vaapi', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=60000/1001',
           '-frames:v', '65', '-vf', f'format=nv12,setsar={sar},setparams=range=tv:colorspace={standard}'
           f':color_primaries={standard}:color_trc={standard},hwupload', '-c:v', codec + '_vaapi',
           '-colorspace', standard, '-color_trc', standard, '-color_primaries', standard, '-color_range', 'tv',
           '-bf', '0', '-g', '30', '-b:v', '2M', '-y', path)
        ff('-i', path, '-c:v', 'copy', '-f', codec, '-y', raw)
        sw = decode(path, False)
        if len(sw) != 65 or decode(raw, False) != sw or decode(raw, True) != sw:
            raise ValueError(f'{codec} {container} parameter set mismatch')
        rows = subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries',
                                        'packet=duration_time', '-of', 'csv=p=0', raw], timeout=10)
        durations = [float(s) for s in rows.splitlines()]
        if len(durations) != 65 or any(abs(d - 1001/60000) > 2e-6 for d in durations):
            raise ValueError(f'{codec} {container} packet timing mismatch')
        expected = {'color_range': 'tv', 'color_space': standard, 'color_primaries': standard,
                    'color_transfer': standard, 'sample_aspect_ratio': sar.replace('/', ':')}
        for video in (path, raw):
            check_frames(video, expected, 65)
    raw = 'full.' + codec
    ff('-init_hw_device', 'vaapi', '-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=60',
       '-frames:v', '6', '-vf', 'format=nv12,setparams=range=pc:colorspace=bt709,hwupload',
       '-c:v', codec + '_vaapi', '-colorspace', 'bt709', '-color_range', 'pc',
       '-bf', '0', '-b:v', '4M', '-f', codec, '-y', raw)
    check_frames(raw, {'color_range': 'pc', 'color_space': 'bt709'}, 6)
    print(codec, 'MP4, Matroska and TS remux, 195 frames at 60000/1001 + 6 full-range frames PASS', flush=True)


def rate_control(codec):
    def encode(*args):
        ff('-init_hw_device', 'vaapi', '-f', 'lavfi', '-i', 'testsrc2=size=1280x720:rate=30',
           '-frames:v', '120', '-vf', 'format=nv12,hwupload', '-c:v', codec + '_vaapi',
           '-bf', '0', '-g', '30', *args, '-y', 'rate.mp4')
        info = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-show_streams',
                                                   '-of', 'json', 'rate.mp4'], timeout=10))['streams'][0]
        if int(info['nb_frames']) != 120:
            raise ValueError(f'{codec} lost frames in {args}')
        return int(info['bit_rate'])

    # The VA ceiling may be twice the requested average. Check the actual
    # file size over several GOPs, independently of any driver trace.
    avg = encode('-b:v', '4M')
    cbr = encode('-rc_mode', 'CBR', '-b:v', '4M', '-maxrate', '4M')
    q18 = encode('-rc_mode', 'CQP', '-qp', '18')
    q38 = encode('-rc_mode', 'CQP', '-qp', '38')
    print(codec, 'bit/s', 'VBR', avg, 'CBR', cbr, 'QP18', q18, 'QP38', q38, flush=True)
    if not (2_800_000 <= avg <= 5_200_000 and 3_200_000 <= cbr <= 4_800_000 and q18 > 2 * q38 > 0):
        raise ValueError(f'{codec} rate control mismatch')


def transcode(video, source, size, count):
    # Compare hardware decode -> encode without a download, in both directions.
    # The encoder must wait for an input to be released before it can be
    # decoded into again. Hardware output should be independent of queue depth.
    codec = 'hevc' if source == 'h264' else 'h264'
    rate = '32M' if size == '3840x2160' else '8M'
    digest = None
    for depth in (1, 2, 4):
        ff('-hwaccel', 'vaapi', '-hwaccel_output_format', 'vaapi', '-i', video,
           '-c:v', codec + '_vaapi', '-bf', '0', '-g', '60', '-b:v', rate, '-async_depth', str(depth),
           '-fps_mode', 'passthrough', '-y', 'pipeline.mp4', depth=depth, direct=count)
        coded = ff('-i', 'pipeline.mp4', '-c', 'copy', '-f', 'hash', '-')
        if digest is not None and digest != coded:
            raise ValueError(f'{source}->{codec} {size} coded output varies at depth {depth}')
        digest = coded
    frames = decode('pipeline.mp4', True)
    if len(frames) != count or frames != decode('pipeline.mp4', False):
        raise ValueError(f'{source}->{codec} {size} transcode decode mismatch')
    print(f'{source}->{codec} {size} direct at depths 1/2/4, {count} identical frames PASS', flush=True)


def exercise(codec, size, count):
    video = codec in ('h264', 'hevc')
    name = 'result.mp4' if video else 'result.webm'
    device = ['-vaapi_device', DEVICE] if video else []
    encoder = (['-vf', 'format=nv12,hwupload', '-c:v', codec + '_vaapi', '-bf', '0'] if video else
               ['-c:v', codec, '-threads', '3', '-cpu-used', '8'])
    start = time.monotonic()
    ff(*device, '-f', 'lavfi', '-i', 'testsrc2=size=' + size + ':rate=60',
       '-frames:v', str(count), *encoder, '-b:v', '8M', '-y', name)
    fps = count / (time.monotonic() - start)
    info = json.loads(subprocess.check_output(['ffprobe', '-v', 'error', '-show_streams',
                                               '-of', 'json', name], timeout=10))['streams'][0]
    if str(info['width']) + 'x' + str(info['height']) != size:
        raise ValueError(f'{codec} incorrect frame dimensions')
    sw = decode(name, False)
    hw = decode(name, True)
    if len(hw) != count or len(set(hw)) < count // 2 or hw != sw:
        raise ValueError(f'{codec} {size} mismatch, frames={len(hw)}/{count}, '
                         f'different={sum(a != b for a, b in zip(hw, sw))}')
    print(codec, size, len(hw), 'frames match', f'encode {fps:.1f} fps' if video else '', flush=True)
    if video and size == '1920x1080' and fps < 60:
        raise ValueError('1080p60 throughput not reached')
    if video:
        transcode(name, codec, size, count)


# No window server and no explicit device for VA initialization or decoding.
os.environ.pop('DISPLAY', None)
os.environ.pop('WAYLAND_DISPLAY', None)
ff('-init_hw_device', 'vaapi', '-f', 'lavfi', '-i', 'testsrc2=size=640x360:rate=30',
   '-frames:v', '16', '-vf', 'format=nv12,hwupload', '-c:v', 'h264_vaapi', '-bf', '0',
   '-b:v', '2M', '-y', 'auto.mp4')
if decode('auto.mp4', True) != decode('auto.mp4', False):
    raise ValueError('headless VA selection failed')
print('Headless VA-API discovery PASS', flush=True)
elementary()
bframes()
ten_bit()
for codec in ('h264', 'hevc'):
    rate_control(codec)
    containers(codec)
    exercise(codec, '1920x1080', 240)
for codec in ('libvpx-vp9', 'libaom-av1'):
    exercise(codec, '640x360', 32)
if '--4k' in sys.argv:
    for codec in ('h264', 'hevc'):
        exercise(codec, '3840x2160', 120)
