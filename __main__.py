"""Install the Tokyo desk clock and synchronize the Tab5 RTC in UTC."""
import argparse
import hashlib
import getpass
from datetime import date, datetime, timezone, timedelta
import json
from urllib.request import urlopen
import importlib.util
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

def fetch_weather():
    endpoint = ("https://api.open-meteo.com/v1/forecast?latitude=35.68&longitude=139.76"
                "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
                "&hourly=relative_humidity_2m,wind_speed_10m&wind_speed_unit=ms"
                "&timezone=Asia%2FTokyo&forecast_days=7")
    with urlopen(endpoint, timeout=12) as response:
        payload = json.load(response)
    daily = payload["daily"]
    hourly = payload["hourly"]
    by_day = {}
    for stamp, rh, wind in zip(hourly["time"], hourly["relative_humidity_2m"], hourly["wind_speed_10m"], strict=True):
        hours = by_day.setdefault(stamp[:10], ["ffffff"] * 24)
        humidity = round(rh) if rh is not None and 0 <= rh <= 100 else 255
        speed = round(wind * 10) if wind is not None and 0 <= wind < 6553 else 65535
        hours[int(stamp[11:13])] = f"{humidity:02x}{speed:04x}"
    records = []
    if len(daily["time"]) != 7:
        raise ValueError("7日分の日付がありません。")
    for i, iso_date in enumerate(daily["time"]):
        day = (date.fromisoformat(iso_date) - date(1970, 1, 1)).days
        values = [round(daily[key][i]) for key in (
            "weather_code", "temperature_2m_max", "temperature_2m_min", "precipitation_probability_max")]
        profile = bytes.fromhex("".join(by_day[iso_date]))
        code, high, low, rain = values
        if not (19723 <= day < 47482 and 0 <= code <= 99 and -100 <= low <= high <= 100
                and 0 <= rain <= 100 and (not records or day == records[-1][0]+1)):
            raise ValueError("週間予報の値または日付が不正です。")
        records.append((day, values, profile))
    return records


def pack_week(records):
    week = bytearray(672)
    for day, values, profile in records:
        slot = day % 7
        struct.pack_into("<5i", week, slot*20, day, *values)
        hours = list(struct.iter_unpack(">BH", profile))
        struct.pack_into("<i24B24H", week, 140+slot*76, day,
                         *(rh for rh, _ in hours), *(wind for _, wind in hours))
    return week


def update_weather(connection, records):
    for day, values, profile in records:
        command = "WX " + " ".join(map(str, [day, *values])) + "\n"
        profile = profile.hex()
        for message, ack in [(command, f"WX OK {day}"), (f"WH {day} {profile}\n", f"WH OK {day}")]:
            token = ack.encode()
            for attempt in range(4):
                connection.write(message.encode())
                connection.timeout = 1
                if token in connection.read_until(token, 4096):
                    break
            else:
                raise OSError(f"日番号 {day} の予報保存を確認できませんでした。")
    print("東京の7日間予報を保存しました。")


def prepare_image(image, installed_at, records):
    # This field occupies a fixed slot in the unsigned ESP application image.
    marker = b"Open-Meteo   Last Update: --/-- --:--"
    if (image[:1] != b"\xe9" or image[23] != 1 or
            hashlib.sha256(image[:-32]).digest() != image[-32:] or
            image.count(marker + b"\0") != 1):
        raise ValueError("時計ファームウェアの書き込み日時欄を確認できません。")
    stamp = installed_at.astimezone(timezone(timedelta(hours=9))).strftime("%m/%d %H:%M")
    replacement = marker[:-11] + stamp.encode("ascii")
    result = bytearray(image)
    start = image.index(marker)
    result[start:start + len(marker)] = replacement
    # ESP's checksum XORs the segment payload bytes. Only this slot changed.
    for before, after in zip(marker, replacement, strict=True):
        result[-33] ^= before ^ after
    seed_marker = b"Tab5WeatherSeed1"
    if image.count(seed_marker) != 1:
        raise ValueError("週間予報の書き込み欄を確認できません。")
    start = image.index(seed_marker) + len(seed_marker)
    seed = struct.pack("<I", int(installed_at.timestamp())) + pack_week(records)
    if image[start:start + len(seed)] != bytes(len(seed)):
        raise ValueError("週間予報の書き込み欄が不正です。")
    result[start:start + len(seed)] = seed
    for value in seed:
        result[-33] ^= value
    result[-32:] = hashlib.sha256(result[:-32]).digest()
    return result

def run_esptool(command, *, capture=False):
    # esptool prints this line before toggling RTS. Bound that stage independently
    # of flash transfer speed, including when the USB port disappears on reset.
    timed_out = threading.Event()
    lines = []
    with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          text=True, errors="replace") as child:
        def stop_reset():
            if child.poll() is None:
                timed_out.set()
                child.kill()

        timer = None
        try:
            for line in child.stdout:
                print(line, end="", flush=True)
                if capture:
                    lines.append(line)
                if timer is None and "hard resetting via rts pin" in line.lower():
                    timer = threading.Timer(5, stop_reset)
                    timer.start()
            status = child.wait()
        finally:
            if timer is not None:
                timer.cancel()
                timer.join()
        if timed_out.is_set():
            sys.exit("RTSリセットの完了応答が5秒以内に得られなかったため終了しました。")
        if status:
            raise subprocess.CalledProcessError(status, command)
    return "".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", help="Tab5 USB serial port")
    parser.add_argument("--landscape", action="store_true", help="横画面版を書き込む（既定は縦画面）")
    parser.add_argument("--refresh", action="store_true", help="再書き込みせず時刻と予報を更新")
    parser.add_argument("--no-sync", action="store_true", help="書き込み後、USB同期を待たずに終了")
    network = parser.add_mutually_exclusive_group()
    network.add_argument("--wifi", action="store_true", help="USB経由でWi-Fiの接続先を設定する")
    network.add_argument("--forget-wifi", action="store_true", help="保存した接続先を削除する")
    args = parser.parse_args()
    if args.no_sync and (args.refresh or args.wifi or args.forget_wifi):
        parser.error("--no-sync は --refresh・--wifi・--forget-wifi と併用できません。")
    if importlib.util.find_spec("esptool") is None:
        cached = sorted(Path.home().glob("Documents/Codex/*/*/work/stationapi-mcp/firmware/.build/idf-tools/python_env/*/bin/python"))
        if cached and not os.environ.get("CLOCK_PYTHON_SELECTED"):
            os.environ["CLOCK_PYTHON_SELECTED"] = "1"
            os.execv(str(cached[-1]), [str(cached[-1]), *sys.argv])
        sys.exit("Python環境に esptool 5.x が必要です: python3 -m pip install 'esptool>=5,<6'")
    import serial
    from serial.tools.list_ports import comports
    port = args.port
    if port is None:
        devices = [p.device for p in comports() if (p.vid,p.pid)==(0x303a,0x1001)]
        if len(devices)!=1:
            sys.exit("Tab5のUSBシリアルポートを1台だけ接続するか、--port で指定してください。")
        port = devices[0]
    setup_command = None
    if args.wifi:
        ssid = input("Wi-Fi SSID: ").encode()
        if not 1 <= len(ssid) <= 32 or b"\0" in ssid:
            sys.exit("SSID は1〜32バイトで指定してください。")
        password = getpass.getpass("Wi-Fi パスワード（オープンネットワークは空欄）: ").encode()
        if password and not (8 <= len(password) <= 63 or re.fullmatch(b"[0-9A-Fa-f]{64}", password)):
            sys.exit("パスワードは8〜63バイト、または64桁の16進数で指定してください。")
        setup_command = f"NET SET {ssid.hex()} {password.hex()}\n".encode()
    elif args.forget_wifi:
        setup_command = b"NET OFF\n"
    if not args.refresh:
        print("書き込み前に東京の7日間予報を取得します。", flush=True)
        try:
            records = fetch_weather()
        except (OSError, ValueError, KeyError, TypeError, IndexError, OverflowError) as exc:
            sys.exit(f"予報を取得できなかったため、書き込みを開始せず終了しました。{exc}")
        fetched_at = datetime.now(timezone.utc)
        command = [sys.executable,"-u","-m","esptool","--chip","esp32p4","--port",port]
        identity = run_esptool(command+["chip-id"], capture=True)
        version = re.search(r"ESP32-P4[^\n]*?revision v(\d+)\.(\d+)",identity,re.I)
        if not version:
            sys.exit("ESP32-P4のリビジョンを確認できません。")
        major, minor = map(int,version.groups())
        folder = "early" if major<3 else "v3"
        with tempfile.TemporaryDirectory() as directory, zipfile.ZipFile(sys.argv[0]) as archive:
            files=[]
            for offset,name in [("0x2000","bootloader.bin"),("0x8000","partition-table.bin"),("0x10000","Tab5Clock.bin")]:
                path=Path(directory)/name
                prefix = "landscape/" if args.landscape and name=="Tab5Clock.bin" else ""
                payload = archive.read(f"{prefix}{folder}/{name}")
                if name == "Tab5Clock.bin":
                    payload = prepare_image(payload, fetched_at, records)
                path.write_bytes(payload)
                files.extend([offset,str(path)])
            run_esptool(command+["write-flash",*files])
        print("ファームウェアの書き込みが完了しました。", flush=True)
        if args.no_sync:
            return
    print("USB時刻同期の応答を待っています（最大10秒）。", flush=True)
    deadline=time.monotonic()+10
    last_problem=f"{port} でTab5から時刻同期の応答を受信できませんでした。"
    while time.monotonic()<deadline:
        try:
            device=serial.Serial(port=None,baudrate=115200,timeout=.25,write_timeout=2)
            device.dtr=False
            device.rts=False
            device.port=port
            with device as connection:
                pending=b""
                next_send=0.0
                while time.monotonic()<deadline:
                    if time.monotonic()>=next_send:
                        connection.write(f"\nSYNC {int(time.time())}\n".encode())
                        next_send=time.monotonic()+2
                    chunk=connection.read_until(b"\n",4096)
                    pending=(pending+chunk+connection.read(connection.in_waiting))[-8192:]
                    if b"CLOCK ERROR" in pending:
                        sys.exit("Tab5は応答しましたが、システム時刻を設定できませんでした。")
                    if b"CLOCK SYNCED" in pending or b"CLOCK VOLATILE" in pending:
                        if b"CLOCK VOLATILE" in pending:
                            print("時刻を設定しました。内蔵時計への保存に失敗したため、再起動後は再同期が必要です。")
                        else:
                            print("時計の起動と時刻設定を確認しました。")
                        if setup_command is not None:
                            connection.write(setup_command)
                            connection.timeout = 3
                            if b"NET SAVED" not in connection.read_until(b"NET SAVED",4096):
                                sys.exit("Wi-Fi設定の保存応答を確認できませんでした。")
                            print("Wi-Fi設定を保存しました。再起動後にUSB同期を再開します。")
                            setup_command = None
                            deadline = time.monotonic() + 35
                            time.sleep(1.5)
                            break
                        if not args.refresh:
                            return
                        try:
                            print("7日間予報を取得して転送します。", flush=True)
                            update_weather(connection, fetch_weather())
                        except (OSError, KeyError, ValueError, IndexError, TypeError) as exc:
                            sys.exit(f"予報を更新できませんでした。--refresh で再試行できます。{exc}")
                        return
                    time.sleep(.25)
        except serial.SerialTimeoutException:
            sys.exit(f"{port} を開きましたが、Tab5への送信がタイムアウトしました。")
        except serial.SerialException as exc:
            last_problem=f"{port} のUSB通信に失敗しました。{exc}"
            time.sleep(.25)
    sys.exit(last_problem)
if __name__=="__main__":
    main()
