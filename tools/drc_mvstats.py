"""Motion-vector statistics of an H.264 file via the ffmpeg shared DLLs (ctypes).
usage: mvstats.py file.h264"""
import collections
import ctypes as C
import os
import sys

D = r'C:\Program Files\ffmpeg\bin'
os.add_dll_directory(D)
avu = C.CDLL(os.path.join(D, 'avutil-57.dll'))
avc = C.CDLL(os.path.join(D, 'avcodec-59.dll'))
avf = C.CDLL(os.path.join(D, 'avformat-59.dll'))

for f, r, a in [
    (avf.avformat_open_input, C.c_int, [C.POINTER(C.c_void_p), C.c_char_p, C.c_void_p, C.c_void_p]),
    (avf.av_find_best_stream, C.c_int, [C.c_void_p, C.c_int, C.c_int, C.c_int, C.POINTER(C.c_void_p), C.c_int]),
    (avf.av_read_frame, C.c_int, [C.c_void_p, C.c_void_p]),
    (avc.avcodec_alloc_context3, C.c_void_p, [C.c_void_p]),
    (avc.avcodec_open2, C.c_int, [C.c_void_p, C.c_void_p, C.POINTER(C.c_void_p)]),
    (avc.av_packet_alloc, C.c_void_p, []),
    (avc.av_packet_unref, None, [C.c_void_p]),
    (avc.avcodec_send_packet, C.c_int, [C.c_void_p, C.c_void_p]),
    (avc.avcodec_receive_frame, C.c_int, [C.c_void_p, C.c_void_p]),
    (avu.av_frame_alloc, C.c_void_p, []),
    (avu.av_frame_unref, None, [C.c_void_p]),
    (avu.av_frame_get_side_data, C.c_void_p, [C.c_void_p, C.c_int]),
    (avu.av_dict_set, C.c_int, [C.POINTER(C.c_void_p), C.c_char_p, C.c_char_p, C.c_int]),
]:
    f.restype, f.argtypes = r, a


class SideData(C.Structure):
    _fields_ = [('type', C.c_int), ('data', C.c_void_p), ('size', C.c_size_t)]


class MV(C.Structure):
    _fields_ = [('source', C.c_int32), ('w', C.c_uint8), ('h', C.c_uint8), ('src_x', C.c_int16), ('src_y', C.c_int16),
                ('dst_x', C.c_int16), ('dst_y', C.c_int16), ('flags', C.c_uint64), ('motion_x', C.c_int32),
                ('motion_y', C.c_int32), ('motion_scale', C.c_uint16)]


fmt = C.c_void_p()
assert avf.avformat_open_input(C.byref(fmt), sys.argv[1].encode(), None, None) == 0
dec = C.c_void_p()
si = avf.av_find_best_stream(fmt, 0, -1, -1, C.byref(dec), 0)
ctx = avc.avcodec_alloc_context3(dec)
opts = C.c_void_p()
avu.av_dict_set(C.byref(opts), b'flags2', b'+export_mvs', 0)
avu.av_dict_set(C.byref(opts), b'threads', b'1', 0)
assert avc.avcodec_open2(ctx, dec, C.byref(opts)) == 0
pkt = avc.av_packet_alloc()
frm = avu.av_frame_alloc()
sx = collections.Counter()
sy = collections.Counter()
nf = nmv = left = up = 0
maxl = maxu = 0


def drain():
    global nf, nmv, left, up, maxl, maxu
    while avc.avcodec_receive_frame(ctx, frm) == 0:
        nf += 1
        sd = avu.av_frame_get_side_data(frm, 8)  # AV_FRAME_DATA_MOTION_VECTORS
        if sd:
            s = SideData.from_address(sd)
            n = s.size // C.sizeof(MV)
            arr = (MV * n).from_address(s.data)
            for m in arr:
                # motion = src - dst (in 1/scale px): negative x reads from the left
                mx = m.motion_x / m.motion_scale
                my = m.motion_y / m.motion_scale
                nmv += 1
                sx[(mx > 0) - (mx < 0)] += 1
                sy[(my > 0) - (my < 0)] += 1
                if mx < 0:
                    left += 1
                    maxl = max(maxl, -mx)
                if my < 0:
                    up += 1
                    maxu = max(maxu, -my)
        avu.av_frame_unref(frm)


while avf.av_read_frame(fmt, pkt) >= 0:
    avc.avcodec_send_packet(ctx, pkt)
    avc.av_packet_unref(pkt)
    drain()
avc.avcodec_send_packet(ctx, None)
drain()
print(f'{nf} frames, {nmv} motion vectors (incl. zero/skip)')
print('sign of x (src-dst):', dict(sx), ' sign of y:', dict(sy))
print(f'reading from the left: {left} (max {maxl} px), from above: {up} (max {maxu} px)')
