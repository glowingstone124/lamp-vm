#!/usr/bin/env python3
"""Install a 320x180 RGB565 video at its source frame rate (LBV2).

Work on a private ext4 copy, grow it if necessary, verify the installed stream,
then atomically replace the disk image. Kernel/BIOS bytes before the fixed rootfs
partition at sector 2048 are preserved. Stop VMs using the image before running.
"""
import argparse
from fractions import Fraction
import hashlib
import json
import os
import pathlib
import shutil
import struct
import subprocess
import tempfile

OFFSET = 2048 * 512
FRAME_BYTES = 320 * 180 * 2


def e2tool(name):
    return shutil.which(name) or f'/opt/homebrew/opt/e2fsprogs/sbin/{name}'


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').digest()


def install(source, disk):
    probe = json.loads(subprocess.check_output([
        'ffprobe', '-v', 'error', '-select_streams', 'v:0', '-show_entries',
        'stream=avg_frame_rate,r_frame_rate', '-of', 'json', str(source)]))
    fps = Fraction(probe['streams'][0]['avg_frame_rate'])
    if not 1 <= fps <= 240 or max(fps.numerator, fps.denominator) > 1000000:
        raise ValueError(f'Unsupported source frame rate: {fps}')
    debugfs = e2tool('debugfs')
    with tempfile.TemporaryDirectory(prefix='lamp-video-') as tmpdir:
        tmp = pathlib.Path(tmpdir)
        raw, stream, rootfs = (tmp / n for n in ('frames.rgb', 'boot-video.rgb', 'rootfs.ext4'))
        subprocess.run(['ffmpeg', '-v', 'error', '-i', str(source), '-map', '0:v:0',
                        '-an', '-vf', f'fps={fps.numerator}/{fps.denominator},scale=320:180:force_original_aspect_ratio=decrease,pad=320:180:(ow-iw)/2:(oh-ih)/2',
                        '-pix_fmt', 'rgb565le', '-f', 'rawvideo', str(raw)], check=True)
        size = raw.stat().st_size
        if not size or size % FRAME_BYTES or size + 24 > 0x7fffffff:
            raise ValueError('Invalid or oversized converted frame stream')
        frames = size // FRAME_BYTES
        with stream.open('wb') as dst, raw.open('rb') as src:
            dst.write(struct.pack('<4sIIIII', b'LBV2', 320, 180, frames, fps.numerator, fps.denominator))
            shutil.copyfileobj(src, dst)
        with disk.open('rb') as src, rootfs.open('wb') as dst:
            src.seek(OFFSET)
            shutil.copyfileobj(src, dst)
        # ext4 superblock magic, block count, free count and block size.
        with rootfs.open('rb') as f:
            f.seek(1024)
            sb = f.read(1024)
        if len(sb) != 1024 or struct.unpack_from('<H', sb, 56)[0] != 0xef53:
            raise ValueError('Expected ext4 at sector 2048; disk unchanged')
        subprocess.run([debugfs, '-w', '-R', 'rm /boot-video.rgb', str(rootfs)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=True)
        check = subprocess.run([e2tool('e2fsck'), '-fy', str(rootfs)], capture_output=True, text=True)
        if check.returncode not in (0, 1):
            raise RuntimeError(check.stdout + check.stderr)
        with rootfs.open('rb') as f:
            f.seek(1024)
            sb = f.read(1024)
        blocks, free, log_size = (struct.unpack_from('<I', sb, at)[0] for at in (4, 12, 24))
        block_size = 1024 << log_size
        required = (blocks - free) * block_size + size + 64 * 1024**2
        if required > blocks * block_size:
            quantum = 128 * 1024**2
            capacity = ((required + quantum - 1) // quantum) * quantum
            with rootfs.open('r+b') as f:
                f.truncate(capacity)
            subprocess.run([e2tool('resize2fs'), str(rootfs)], check=True)
        subprocess.run([debugfs, '-w', '-R', f'write {stream} /boot-video.rgb', str(rootfs)], check=True)
        verify = tmp / 'verify.rgb'
        subprocess.run([debugfs, '-R', f'dump /boot-video.rgb {verify}', str(rootfs)], check=True)
        if digest(verify) != digest(stream):
            raise RuntimeError('Installed stream verification failed; disk unchanged')
        # Same-directory staging ensures rename is atomic and old open disks
        # remain intact. Copy the latest kernel prefix only at commit time.
        staged = None
        try:
            with tempfile.NamedTemporaryFile(prefix='.video-disk-', dir=disk.parent, delete=False) as dst:
                staged = pathlib.Path(dst.name)
                with disk.open('rb') as src:
                    prefix = src.read(OFFSET)
                if len(prefix) != OFFSET:
                    raise ValueError('Truncated disk prefix')
                dst.write(prefix)
                with rootfs.open('rb') as src:
                    shutil.copyfileobj(src, dst)
                dst.flush()
                os.fsync(dst.fileno())
            os.chmod(staged, disk.stat().st_mode & 0o777)
            os.replace(staged, disk)
        finally:
            if staged is not None:
                staged.unlink(missing_ok=True)
        print(f'Installed {frames} frames, {fps} FPS, {float(frames / fps):.3f}s; disk {disk.stat().st_size / 1024**2:.0f} MiB')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=pathlib.Path)
    parser.add_argument('--disk', type=pathlib.Path, default=pathlib.Path('disk.img'))
    args = parser.parse_args()
    install(args.input.resolve(), args.disk.resolve())


if __name__ == '__main__':
    main()
