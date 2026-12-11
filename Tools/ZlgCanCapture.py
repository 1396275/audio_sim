"""Receive-only Windows bridge for the x86 ZLG USBCANFD-200U SDK."""

import base64
import ctypes as c
import json
import os
from pathlib import Path
import sys
import threading
import time


USBCANFD_200U = 41
CLASSIC = 0
FD = 1
LISTEN_ONLY = 1
OK = 1
OFFLINE = 3
INVALID_COUNT = 0xFFFFFFFF
BATCH_SIZE = 256


class ClassicConfig(c.Structure):
    _fields_ = [
        ("accept_code", c.c_uint32), ("accept_mask", c.c_uint32),
        ("reserved", c.c_uint32), ("filter", c.c_uint8),
        ("timing0", c.c_uint8), ("timing1", c.c_uint8), ("mode", c.c_uint8),
    ]


class FDConfig(c.Structure):
    _fields_ = [
        ("accept_code", c.c_uint32), ("accept_mask", c.c_uint32),
        ("arbitration_timing", c.c_uint32), ("data_timing", c.c_uint32),
        ("prescaler", c.c_uint32), ("filter", c.c_uint8),
        ("mode", c.c_uint8), ("padding", c.c_uint16), ("reserved", c.c_uint32),
    ]


class ChannelConfig(c.Union):
    _fields_ = [("classic", ClassicConfig), ("fd", FDConfig)]


class InitConfig(c.Structure):
    _fields_ = [("kind", c.c_uint32), ("config", ChannelConfig)]


class ClassicFrame(c.Structure):
    _fields_ = [
        ("identifier", c.c_uint32), ("length", c.c_uint8),
        ("padding", c.c_uint8 * 3), ("data", c.c_uint8 * 8),
    ]


class FDFrame(c.Structure):
    _fields_ = [
        ("identifier", c.c_uint32), ("length", c.c_uint8),
        ("flags", c.c_uint8), ("padding", c.c_uint8 * 2), ("data", c.c_uint8 * 64),
    ]


class ClassicReceive(c.Structure):
    _fields_ = [("frame", ClassicFrame), ("timestamp_us", c.c_uint64)]


class FDReceive(c.Structure):
    _fields_ = [("frame", FDFrame), ("timestamp_us", c.c_uint64)]


class ChannelError(c.Structure):
    _fields_ = [("code", c.c_uint32), ("details", c.c_uint8 * 4)]


class Driver:
    def __init__(self, sdk):
        if c.sizeof(c.c_void_p) != 4:
            raise RuntimeError("The ZCANPRO Python runtime must be 32-bit.")
        if tuple(c.sizeof(t) for t in (InitConfig, ClassicReceive, FDReceive)) != (32, 24, 80):
            raise RuntimeError("The ZLG receive structures do not match the Windows SDK ABI.")

        sdk = Path(sdk).resolve()
        if not (sdk / "kerneldlls" / "USBCANFD.dll").is_file():
            raise RuntimeError("USBCANFD.dll was not found in the selected ZCANPRO installation.")
        self.dll_dirs = [os.add_dll_directory(str(path)) for path in (sdk, sdk / "kerneldlls")]
        os.chdir(str(sdk))
        library = c.WinDLL(str(sdk / "zlgcan.dll"))
        uint = c.c_uint32
        handle = c.c_void_p
        self.open_device = self.bind(library, "ZCAN_OpenDevice", handle, uint, uint, uint)
        self.close_device = self.bind(library, "ZCAN_CloseDevice", uint, handle)
        self.set_value = self.bind(library, "ZCAN_SetValue", uint, handle, c.c_char_p, c.c_char_p)
        self.init_channel = self.bind(library, "ZCAN_InitCAN", handle, handle, uint, c.POINTER(InitConfig))
        self.start_channel = self.bind(library, "ZCAN_StartCAN", uint, handle)
        self.reset_channel = self.bind(library, "ZCAN_ResetCAN", uint, handle)
        self.pending = self.bind(library, "ZCAN_GetReceiveNum", uint, handle, c.c_uint8)
        self.online = self.bind(library, "ZCAN_IsDeviceOnLine", uint, handle)
        self.channel_error = self.bind(library, "ZCAN_ReadChannelErrInfo", uint, handle, c.POINTER(ChannelError))
        self.read = {
            CLASSIC: self.bind(library, "ZCAN_Receive", uint, handle, c.POINTER(ClassicReceive), uint, c.c_int),
            FD: self.bind(library, "ZCAN_ReceiveFD", uint, handle, c.POINTER(FDReceive), uint, c.c_int),
        }

    @staticmethod
    def bind(library, name, restype, *argtypes):
        function = getattr(library, name)
        function.argtypes = argtypes
        function.restype = restype
        return function

    def configure(self, device, number, settings):
        def set_property(name, value):
            key = "{}/{}".format(number, name).encode("ascii")
            if self.set_value(device, key, str(value).encode("ascii")) != OK:
                raise RuntimeError("CAN{} could not set {} to {}.".format(number, name, value))

        # The FD controller's bitrate properties apply to classic reception
        # as well. Classic mode only publishes classic data frames.
        set_property("canfd_abit_baud_rate", settings["arbitration"])
        set_property("canfd_dbit_baud_rate", settings["data"])
        set_property("canfd_standard", int(settings["mode"] == "fd-non-iso"))
        config = InitConfig()
        config.kind = FD
        config.config.fd.accept_mask = 0xFFFFFFFF
        config.config.fd.mode = LISTEN_ONLY
        channel = self.init_channel(device, number, c.byref(config))
        if not channel:
            raise RuntimeError("CAN{} listen-only initialization failed.".format(number))
        if self.start_channel(channel) != OK:
            self.reset_channel(channel)
            raise RuntimeError("CAN{} could not start.".format(number))
        return channel


def emit(message):
    print(json.dumps(message, separators=(",", ":")), flush=True)


def qpc_clock():
    kernel = c.WinDLL("kernel32")
    ticks = c.c_longlong()
    frequency = c.c_longlong()
    for name in ("QueryPerformanceFrequency", "QueryPerformanceCounter"):
        function = getattr(kernel, name)
        function.argtypes = [c.POINTER(c.c_longlong)]
        function.restype = c.c_int
    if not kernel.QueryPerformanceFrequency(c.byref(frequency)):
        raise RuntimeError("Windows did not provide a performance counter frequency.")

    def now_us():
        kernel.QueryPerformanceCounter(c.byref(ticks))
        return ticks.value * 1000000 // frequency.value

    return now_us


def receive(driver, handle, number, kind, buffer, clock):
    waiting = driver.pending(handle, kind)
    if waiting == INVALID_COUNT:
        raise RuntimeError("CAN{} receive queue is unavailable.".format(number))
    if not waiting:
        return []
    wanted = min(waiting, BATCH_SIZE)
    count = driver.read[kind](handle, buffer, wanted, 0)
    arrived_us = clock()
    if count > wanted:
        raise RuntimeError("CAN{} returned an invalid receive count.".format(number))

    newest = max(range(count), key=lambda i: buffer[i].timestamp_us) if count else -1
    drained = waiting <= wanted and driver.pending(handle, kind) == 0
    rows = []
    for i in range(count):
        entry = buffer[i]
        frame = entry.frame
        extended = (frame.identifier & 0x80000000) != 0
        remote = (frame.identifier & 0x40000000) != 0
        error = (frame.identifier & 0x20000000) != 0
        identifier = frame.identifier & (0x1FFFFFFF if extended or error else 0x7FF)
        flags = int(extended) | (8 if remote else 0) | (16 if error else 0)
        if kind == FD:
            flags |= 2 | (4 if frame.flags & 1 else 0) | (32 if frame.flags & 2 else 0)
        length = min(int(frame.length), len(frame.data))
        rows.append([number, identifier, flags, int(entry.timestamp_us), arrived_us,
                     length, bytes(frame.data[:0 if remote else length]).hex(), int(drained and i == newest)])
    return rows


def capture(driver, settings):
    device = driver.open_device(USBCANFD_200U, settings["index"], 0)
    if not device:
        raise RuntimeError("Cannot open USBCANFD-200U index {}. Check the driver and device availability.".format(settings["index"]))

    stopped = threading.Event()

    def wait_for_parent():
        try:
            os.read(sys.stdin.fileno(), 1)
        finally:
            stopped.set()

    threading.Thread(target=wait_for_parent, daemon=True).start()
    channels = []
    try:
        clock = qpc_clock()
        for number, options in enumerate(settings["channels"]):
            if options["enabled"]:
                channels.append((number, driver.configure(device, number, options), options["mode"]))
        emit({"type": "ready"})
        buffers = {CLASSIC: (ClassicReceive * BATCH_SIZE)(), FD: (FDReceive * BATCH_SIZE)()}
        last_status = time.monotonic()
        last_errors = {}
        while not stopped.is_set():
            got_frames = False
            for number, handle, mode in channels:
                for kind, buffer in buffers.items():
                    rows = receive(driver, handle, number, kind, buffer, clock)
                    if rows:
                        got_frames = True
                        if mode != "classic" or kind == CLASSIC:
                            emit({"type": "frames", "rows": rows})

            if time.monotonic() - last_status >= 0.25:
                last_status = time.monotonic()
                if driver.online(device) == OFFLINE:
                    raise RuntimeError("USBCANFD-200U disconnected.")
                for number, handle, _ in channels:
                    error = ChannelError()
                    if driver.channel_error(handle, c.byref(error)) == OK and error.code != last_errors.get(number, 0):
                        last_errors[number] = error.code
                        emit({"type": "bus", "channel": number, "code": error.code})
            if not got_frames:
                stopped.wait(0.002)
    finally:
        for _, handle, _ in channels:
            driver.reset_channel(handle)
        driver.close_device(device)


def main():
    settings = json.loads(base64.b64decode(sys.argv[1]).decode("utf-8"))
    try:
        driver = Driver(settings["sdk"])
        if settings.get("probe"):
            emit({"type": "probe", "bits": 8 * c.sizeof(c.c_void_p)})
        else:
            capture(driver, settings)
    except (OSError, RuntimeError) as error:
        emit({"type": "error", "message": str(error)})
        sys.exit(1)


if __name__ == "__main__":
    main()
