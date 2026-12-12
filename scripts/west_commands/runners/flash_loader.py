# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Runner that programs a flash device through the Zephyr flash loader.

The flash loader is a Zephyr image with CONFIG_FLASH_LOADER that runs from
RAM, built by sysbuild with SB_CONFIG_FLASH_LOADER. The runner starts the
GDB server of the board with "west debugserver", loads the loader into RAM,
and drives it through its mailbox to program the parts of the image that
are outside the internal flash. The internal flash part goes to the usual
flash runner of the board.
"""

import contextlib
import os
import shutil
import signal
import socket
import struct
import subprocess
import time
import zlib
from pathlib import Path

from elftools.elf.elffile import ELFFile
from intelhex import IntelHex

from runners.core import BuildConfiguration, RunnerCaps, ZephyrBinaryRunner

LOADER_MAGIC = 0x52444C5A  # "ZLDR"
LOADER_VERSION = 1

# Mailbox header, see struct loader_mailbox in subsys/flash_loader
HDR_FMT = '<4Ii11I'
HDR_FIELDS = ('magic', 'version', 'buf_size', 'cmd', 'status', 'addr', 'len', 'crc',
              'flash_ready', 'flash_size', 'erase_block', 'write_block', 'mm_base',
              'jedec_id', 'cmd_count', 'reserved')
HDR_SIZE = struct.calcsize(HDR_FMT)
OFFSET = {name: 4 * i for i, name in enumerate(HDR_FIELDS)}
# cmd, status, addr, len and crc are consecutive and written in one packet
ARGS_FMT = '<IiIII'

CMD_INFO = 1
CMD_ERASE = 2
CMD_WRITE = 3
CMD_READ = 4
CMD_CRC = 5
CMD_FINISH = 6

# GDB register numbers of the ARM M-profile target description
REG_SP = 13
REG_PC = 15

# Cortex-M Application Interrupt and Reset Control Register: system reset
AIRCR = 0xE000ED0C
AIRCR_SYSRESETREQ = 0x05FA0004


class RspError(RuntimeError):
    pass


class GdbRemote:
    """Minimal GDB Remote Serial Protocol client, all-stop mode."""

    def __init__(self, port, connect_timeout):
        deadline = time.monotonic() + connect_timeout
        while True:
            try:
                self.sock = socket.create_connection(('127.0.0.1', port), timeout=1)
                break
            except OSError:
                if time.monotonic() > deadline:
                    raise RspError(f'no GDB server on port {port}') from None
                time.sleep(0.2)
        # Small packets back to back: without this, Nagle's algorithm holds
        # each one until the previous segment is acknowledged.
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.rx = bytearray()
        self.packet_size = 1024
        self.ack = True

    def close(self):
        self.sock.close()

    def _fill(self, deadline):
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError('GDB server did not answer in time')
        self.sock.settimeout(remaining)
        try:
            data = self.sock.recv(65536)
        except TimeoutError:
            raise TimeoutError('GDB server did not answer in time') from None
        if not data:
            raise RspError('GDB server closed the connection')
        self.rx += data

    def _recv_ack(self, deadline):
        while True:
            while not self.rx:
                self._fill(deadline)
            c = self.rx[0]
            del self.rx[0]
            if c in b'+-':
                return c == ord('+')

    @staticmethod
    def _decode(body):
        out = bytearray()
        i = 0
        while i < len(body):
            c = body[i]
            if c == 0x7D:  # '}': escaped byte
                out.append(body[i + 1] ^ 0x20)
                i += 2
            elif c == 0x2A:  # '*': run-length encoding of the previous byte
                out += out[-1:] * (body[i + 1] - 29)
                i += 2
            else:
                out.append(c)
                i += 1
        return bytes(out)

    @staticmethod
    def _is_output(reply):
        """Console output from the server: 'O' followed by hex text."""
        if len(reply) < 3 or reply[0] != 'O' or len(reply) % 2 == 0:
            return False
        try:
            bytes.fromhex(reply[1:])
        except ValueError:
            return False
        return True

    def send(self, payload):
        data = payload.encode('latin-1')
        packet = b'$' + data + b'#%02x' % (sum(data) & 0xFF)
        if not self.ack:
            self.sock.sendall(packet)
            return
        for _ in range(3):
            self.sock.sendall(packet)
            if self._recv_ack(time.monotonic() + 5):
                return
        raise RspError(f'GDB server rejected packet {payload[:24]!r}')

    def recv(self, timeout):
        deadline = time.monotonic() + timeout
        while True:
            start = self.rx.find(b'$')
            if start >= 0:
                end = self.rx.find(b'#', start)
                if end >= 0 and len(self.rx) >= end + 3:
                    body = bytes(self.rx[start + 1:end])
                    checksum = int(self.rx[end + 1:end + 3], 16)
                    del self.rx[:end + 3]
                    if sum(body) & 0xFF != checksum:
                        if not self.ack:
                            raise RspError('bad checksum from the GDB server')
                        self.sock.sendall(b'-')
                        continue
                    if self.ack:
                        self.sock.sendall(b'+')
                    return self._decode(body).decode('latin-1')
            self._fill(deadline)

    def command(self, payload, timeout=5):
        self.send(payload)
        while True:
            reply = self.recv(timeout)
            if not self._is_output(reply):
                return reply

    def handshake(self):
        features = self.command('qSupported:swbreak+;hwbreak+').split(';')
        for feature in features:
            if feature.startswith('PacketSize='):
                self.packet_size = int(feature.split('=')[1], 16)
        # Without acks, each packet is one write in each direction
        if 'QStartNoAckMode+' in features and self.command('QStartNoAckMode') == 'OK':
            self.ack = False
        return self.command('?')

    def read_mem(self, addr, length):
        out = bytearray()
        chunk = max(16, (self.packet_size - 16) // 2)
        while length > 0:
            n = min(length, chunk)
            reply = self.command(f'm{addr:x},{n:x}')
            if len(reply) == 3 and reply[0] == 'E':
                raise RspError(f'reading {n} bytes at {addr:#x} failed: {reply}')
            data = bytes.fromhex(reply)
            if not data:
                raise RspError(f'reading at {addr:#x} returned no data')
            out += data
            addr += len(data)
            length -= len(data)
        return bytes(out)

    def write_mem(self, addr, data):
        chunk = max(16, (self.packet_size - 32) // 2)
        for i in range(0, len(data), chunk):
            part = data[i:i + chunk]
            reply = self.command(f'M{addr + i:x},{len(part):x}:{part.hex()}')
            if reply != 'OK':
                raise RspError(f'writing {len(part)} bytes at {addr + i:#x} failed: {reply}')

    def write_reg(self, regnum, value):
        reply = self.command(f'P{regnum:x}={struct.pack("<I", value).hex()}')
        if reply != 'OK':
            raise RspError(f'writing register {regnum} failed: {reply!r}')

    def read_regs(self):
        reply = self.command('g')
        return [int.from_bytes(bytes.fromhex(reply[i:i + 8]), 'little')
                for i in range(0, 16 * 8, 8)]

    def breakpoint(self, addr, insert=True):
        # A hardware breakpoint if the core can have one at this address,
        # else a software one: the loader runs from RAM.
        for kind in ('1', '0'):
            if self.command(f'{"Z" if insert else "z"}{kind},{addr:x},2') == 'OK':
                return
        what = 'setting' if insert else 'removing'
        raise RspError(f'{what} the breakpoint at {addr:#x} failed')

    def resume(self, step=False, timeout=10):
        """Continue or single-step, and wait until the target stops."""
        self.send('s' if step else 'c')
        deadline = time.monotonic() + timeout
        while True:
            try:
                reply = self.recv(max(0.01, deadline - time.monotonic()))
            except TimeoutError:
                self.sock.sendall(b'\x03')
                self.recv(5)
                raise TimeoutError('target did not stop in time, interrupted it') from None
            if self._is_output(reply):
                continue
            if reply[:1] in ('S', 'T'):
                return reply
            raise RspError(f'unexpected stop reply {reply!r}')


class Loader:
    def __init__(self, gdb, elf_path):
        self.gdb = gdb
        with open(elf_path, 'rb') as f:
            elf = ELFFile(f)
            symtab = elf.get_section_by_name('.symtab')
            symbols = {}
            for name in ('flash_loader_mailbox', 'flash_loader_ready', '_vector_start'):
                found = symtab.get_symbol_by_name(name) if symtab else None
                if not found:
                    raise RspError(f'{name} not found in {elf_path}')
                symbols[name] = found[0]['st_value']
            self.segments = [(seg['p_paddr'], seg.data()) for seg in elf.iter_segments()
                             if seg['p_type'] == 'PT_LOAD' and seg['p_filesz'] > 0]
        self.mailbox = symbols['flash_loader_mailbox']
        self.vectors = symbols['_vector_start']
        self.ready = symbols['flash_loader_ready'] & ~1
        self.buf = self.mailbox + HDR_SIZE
        self.hdr = None

    def load(self):
        """Load the loader into RAM and point the CPU at its reset handler."""
        for addr, data in self.segments:
            self.gdb.write_mem(addr, data)
            if self.gdb.read_mem(addr, len(data)) != data:
                raise RspError(f'loader segment at {addr:#x} does not read back')
        sp, reset = struct.unpack('<II', self.gdb.read_mem(self.vectors, 8))
        self.gdb.write_reg(REG_SP, sp)
        self.gdb.write_reg(REG_PC, reset & ~1)
        regs = self.gdb.read_regs()
        if regs[REG_SP] != sp or regs[REG_PC] != reset & ~1:
            raise RspError('the CPU registers did not take the loader entry point')

    def read_header(self):
        raw = self.gdb.read_mem(self.mailbox, HDR_SIZE)
        return dict(zip(HDR_FIELDS, struct.unpack(HDR_FMT, raw), strict=True))

    def start(self, timeout):
        """Let the loader run until it waits for the first command."""
        self.gdb.breakpoint(self.ready)
        self.gdb.resume(timeout=timeout)
        pc = self.gdb.read_regs()[REG_PC]
        if pc != self.ready:
            raise RspError(f'loader stopped at {pc:#x}, not in flash_loader_ready()')
        self.hdr = self.read_header()
        if self.hdr['magic'] != LOADER_MAGIC or self.hdr['version'] != LOADER_VERSION:
            raise RspError(f'no flash loader mailbox (version {LOADER_VERSION}) at '
                           f'{self.mailbox:#x}')

    def _resume(self, timeout):
        # The CPU is stopped on the breakpoint, and a plain continue would stop
        # it there again: step off it, put it back, then continue.
        self.gdb.breakpoint(self.ready, insert=False)
        self.gdb.resume(step=True, timeout=5)
        self.gdb.breakpoint(self.ready)
        self.gdb.resume(timeout=timeout)

    def run(self, cmd, addr=0, length=0, timeout=10):
        """Place a command, let the loader execute it, and return the header."""
        count = self.hdr['cmd_count']
        self.gdb.write_mem(self.mailbox + OFFSET['cmd'],
                           struct.pack(ARGS_FMT, cmd, 0, addr, length, 0))
        # An interrupt taken during the step can bring the CPU back to the
        # breakpoint before the loader has read the command, so retry then.
        for _ in range(3):
            self._resume(timeout)
            self.hdr = self.read_header()
            if self.hdr['cmd_count'] == (count + 1) & 0xFFFFFFFF:
                break
            if self.hdr['cmd'] != cmd:
                raise RspError(f'command {cmd} was not executed')
        else:
            raise RspError(f'command {cmd} was not executed')
        if self.hdr['status'] != 0:
            raise RspError(f'command {cmd} at {addr:#x}, {length} bytes, failed with '
                           f'status {self.hdr["status"]}, see the console of the target')
        return self.hdr

    def erase(self, offset, size):
        # Generous: up to 2 s per 64 KiB block, a chip erase can take tens of seconds
        return self.run(CMD_ERASE, offset, size, timeout=30 + 2 * (size >> 16))

    def write(self, offset, data):
        self.gdb.write_mem(self.buf, data)
        return self.run(CMD_WRITE, offset, len(data))

    def crc(self, offset, size):
        return self.run(CMD_CRC, offset, size, timeout=10 + 5 * (size >> 20))['crc']


def erase_ranges(segments, block):
    """Erase ranges covering the segments, aligned to the erase block, merged."""
    ranges = []
    for off, data in sorted(segments):
        start = off - off % block
        end = -(-(off + len(data)) // block) * block
        if ranges and start <= ranges[-1][1]:
            ranges[-1][1] = max(ranges[-1][1], end)
        else:
            ranges.append([start, end])
    return ranges


class FlashLoaderBinaryRunner(ZephyrBinaryRunner):
    '''Runner front-end for the Zephyr flash loader.'''

    def __init__(self, cfg, loader_dir, gdb_runner, gdb_port, flash_runner, dev_id=None):
        super().__init__(cfg)
        self.loader_dir = loader_dir
        self.gdb_runner = gdb_runner
        self.gdb_port = gdb_port
        self.flash_runner = flash_runner
        self.dev_id = dev_id

    @classmethod
    def name(cls):
        return 'flash_loader'

    @classmethod
    def capabilities(cls):
        return RunnerCaps(commands={'flash'}, dev_id=True)

    @classmethod
    def do_add_parser(cls, parser):
        parser.add_argument('--loader-dir',
                            help='build directory of the flash loader image, which sysbuild '
                                 'builds with SB_CONFIG_FLASH_LOADER')
        parser.add_argument('--gdb-runner', required=True,
                            help='runner that provides the GDB server')
        parser.add_argument('--gdb-port', type=int, required=True,
                            help='port of the GDB server')
        parser.add_argument('--flash-runner',
                            help='runner for the part of the image in the internal flash')

    @classmethod
    def do_create(cls, cfg, args):
        return FlashLoaderBinaryRunner(cfg, args.loader_dir, args.gdb_runner, args.gdb_port,
                                       args.flash_runner, dev_id=args.dev_id)

    def do_run(self, command, **kwargs):
        self.ensure_output('hex')
        internal, external = self._split(IntelHex(self.cfg.hex_file))
        if external:
            self._program_external(external, reset=internal is None)
        if internal is not None:
            self._program_internal(internal)

    def _west(self, *args):
        cmd = [shutil.which('west') or 'west', *args, '-d', self.cfg.build_dir]
        if self.dev_id:
            cmd += ['-i', self.dev_id]
        return cmd

    def _split(self, ih):
        """Split the image into the internal flash part and the other segments."""
        conf = BuildConfiguration(self.cfg.build_dir)
        base = int(str(conf['CONFIG_FLASH_BASE_ADDRESS']), 0)
        end = base + int(str(conf['CONFIG_FLASH_SIZE']), 0) * 1024
        internal = None
        external = []
        for start, stop in ih.segments():
            if base <= start and stop <= end:
                if internal is None:
                    internal = IntelHex()
                    internal.start_addr = ih.start_addr
                internal.merge(ih[start:stop])
            else:
                external.append((start, ih.tobinstr(start=start, size=stop - start)))
        return internal, external

    def _program_internal(self, internal):
        if not self.flash_runner:
            raise RuntimeError('the image has a part in the internal flash, '
                               'but no --flash-runner is set')
        path = Path(self.cfg.build_dir) / 'zephyr' / 'flash_loader_internal.hex'
        internal.write_hex_file(str(path))
        self.logger.info(f'internal flash: {self.flash_runner}')
        self.check_call(self._west('flash', '-r', self.flash_runner, '--hex-file', str(path)))

    def _program_external(self, segments, reset):
        if not self.loader_dir:
            raise RuntimeError('the image has data outside the internal flash, but there is '
                               'no flash loader image: build with SB_CONFIG_FLASH_LOADER=y')
        elf = Path(self.loader_dir) / 'zephyr' / 'zephyr.elf'
        log = open(Path(self.cfg.build_dir) / 'flash_loader_gdbserver.log', 'w')  # noqa: SIM115
        server = self.popen_ignore_int(self._west('debugserver', '-r', self.gdb_runner),
                                       stdin=subprocess.DEVNULL, stdout=log,
                                       stderr=subprocess.STDOUT)
        gdb = None
        try:
            gdb = GdbRemote(self.gdb_port, connect_timeout=30)
            gdb.handshake()
            loader = Loader(gdb, elf)
            loader.load()
            loader.start(timeout=20)
            info = loader.run(CMD_INFO)
            self._load(loader, info, segments)
            t0 = time.monotonic()
            loader.run(CMD_FINISH)
            self.logger.info(f'flash chip reset in {1000 * (time.monotonic() - t0):.0f} ms')
            loader.gdb.breakpoint(loader.ready, insert=False)
            if reset:
                # Nothing for the flash runner to do, so start the application
                with contextlib.suppress(RspError, TimeoutError):
                    gdb.write_mem(AIRCR, struct.pack('<I', AIRCR_SYSRESETREQ))
            with contextlib.suppress(RspError, TimeoutError):
                gdb.command('D')
        finally:
            if gdb is not None:
                gdb.close()
            if server.poll() is None:
                os.killpg(server.pid, signal.SIGINT)
                try:
                    server.wait(5)
                except subprocess.TimeoutExpired:
                    os.killpg(server.pid, signal.SIGKILL)
                    server.wait()
            log.close()

    def _load(self, loader, info, segments):
        mm_base = info['mm_base']
        size = info['flash_size']
        self.logger.info(f'flash loader: {size >> 10} KiB, erase block {info["erase_block"]} B, '
                         f'window {mm_base:#x}, JEDEC ID {info["jedec_id"]:06x}')
        flash_segments = []
        for addr, data in segments:
            if mm_base == 0 or not mm_base <= addr < addr + len(data) <= mm_base + size:
                raise RuntimeError(f'{len(data)} B at {addr:#x} are neither in the internal '
                                   f'flash nor in the flash window {mm_base:#x}, {size} B')
            flash_segments.append((addr - mm_base, data))

        t0 = time.monotonic()
        for start, end in erase_ranges(flash_segments, info['erase_block']):
            loader.erase(start, end - start)
        step = info['buf_size']
        for off, data in flash_segments:
            for i in range(0, len(data), step):
                loader.write(off + i, data[i:i + step])
        for off, data in flash_segments:
            crc = loader.crc(off, len(data))
            if crc != zlib.crc32(data):
                raise RuntimeError(f'{len(data)} B at {off:#x}: CRC {crc:08x}, '
                                   f'expected {zlib.crc32(data):08x}')
        total = sum(len(data) for _, data in flash_segments)
        self.logger.info(f'flash loader: {total} B written and verified in '
                         f'{time.monotonic() - t0:.2f} s')
