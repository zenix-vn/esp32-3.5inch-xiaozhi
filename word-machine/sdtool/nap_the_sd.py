#!/usr/bin/env python3
"""Nạp file tài nguyên Gres260909.bin vào thẻ nhớ của máy học từ 乐爱斯 S8.

Máy chỉ đọc đúng khi file nằm LIỀN MẠCH từ cluster 5. Copy file bằng Explorer làm file bị phân mảnh nên màn hình
hiện thanh đen. Chương trình này ghi thẳng từng sector vào đúng vị trí cũ của file trên thẻ (qua volume), không
đụng tới bảng FAT hay phần còn lại của thẻ. Chỉ nhận file có kích thước đúng bằng file gốc (464.781.312 byte).

Dùng:  NapTheSD.exe                         (giao diện, tự xin quyền Administrator)
Dòng lệnh (chạy bằng python, exe không có console):
       python nap_the_sd.py --list
       python nap_the_sd.py --drive E: --file Gres260909.bin [--yes]
       python nap_the_sd.py --image card.img --file X.bin   (thử trên ảnh thẻ, không cần admin)
Đóng gói: pyinstaller --onefile --windowed --uac-admin --name NapTheSD nap_the_sd.py
"""
import ctypes
import hashlib
import os
import struct
import sys
import threading
from ctypes import wintypes
from pathlib import Path

FILE_SIZE = 464781312        # kích thước file tài nguyên gốc, cố định
FIRST_CLUSTER = 5            # máy cần file bắt đầu ở cluster 5
CHUNK = 4 << 20
HERE = Path(sys.executable if getattr(sys, 'frozen', False) else __file__).resolve().parent


class CardError(Exception):
    pass


# ---------------------------------------------------------------- kiểm tra thẻ
def inspect(f, base=0):
    """Đọc boot sector + thư mục gốc + FAT. Trả về vị trí byte của file trên volume (cộng base)."""
    f.seek(base)
    b = f.read(512)
    if len(b) < 512 or b[510:512] != b'\x55\xaa' or b[0x52:0x5A] != b'FAT32   ':
        raise CardError('Thẻ không phải FAT32 (hoặc không đọc được boot sector).')
    bps, spc, rsv, nfat = struct.unpack_from('<HBHB', b, 0x0B)
    fatsz, = struct.unpack_from('<I', b, 0x24)
    rootcl, = struct.unpack_from('<I', b, 0x2C)
    if bps != 512 or spc == 0:
        raise CardError(f'Cấu trúc thẻ lạ (bytes/sector={bps}).')
    cl = bps * spc
    fat0 = rsv * bps
    data0 = (rsv + nfat * fatsz) * bps

    def cluster_pos(c):
        return data0 + (c - 2) * cl

    # đọc chuỗi FAT của thư mục gốc
    f.seek(base + fat0)
    fat = f.read(fatsz * bps)

    def nxt(c):
        return struct.unpack_from('<I', fat, c * 4)[0] & 0x0FFFFFFF

    root, c = b'', rootcl
    for _ in range(64):
        f.seek(base + cluster_pos(c))
        root += f.read(cl)
        c = nxt(c)
        if c >= 0x0FFFFFF8 or c < 2:
            break
    hit = None
    for i in range(0, len(root), 32):
        e = root[i:i + 32]
        if e[0] == 0:
            break
        if e[0] == 0xE5 or e[11] == 0x0F or e[11] & 0x08:
            continue
        first = (struct.unpack_from('<H', e, 20)[0] << 16) | struct.unpack_from('<H', e, 26)[0]
        size, = struct.unpack_from('<I', e, 28)
        if first == FIRST_CLUSTER:
            hit = (bytes(e[:11]).decode('ascii', 'replace'), size)
            break
    if not hit:
        raise CardError('Không thấy file tài nguyên (bắt đầu ở cluster 5) trong thư mục gốc. '
                        'Đây không phải thẻ của máy học từ, hoặc thẻ đã bị format.')
    name, size = hit
    if size != FILE_SIZE:
        raise CardError(f'File trên thẻ ({name}) dài {size:,} byte, khác {FILE_SIZE:,}. Không dám ghi đè.')
    ncl = -(-size // cl)
    for k in range(ncl):
        c = FIRST_CLUSTER + k
        want = c + 1 if k < ncl - 1 else None
        got = nxt(c)
        if (want is not None and got != want) or (want is None and got < 0x0FFFFFF8):
            raise CardError('File trên thẻ đang bị phân mảnh nên không thể ghi tại chỗ. '
                            'Cần nạp bằng ảnh thẻ đầy đủ (xem HUONG-DAN.md, mục Sự cố).')
    return base + cluster_pos(FIRST_CLUSTER), name


# ---------------------------------------------------------------- ghi / kiểm
def transfer(f, pos, src, progress):
    total = FILE_SIZE
    h = hashlib.sha256()
    with open(src, 'rb') as s:
        f.seek(pos)
        done = 0
        while done < total:
            buf = s.read(min(CHUNK, total - done))
            if not buf:
                raise CardError('File nguồn bị cụt.')
            f.write(buf)       # FILE_SIZE và CHUNK đều chia hết cho 512 nên luôn đúng sector
            h.update(buf)
            done += len(buf)
            progress('Đang ghi', done / total)
    f.flush()
    want = h.hexdigest()
    h2 = hashlib.sha256()
    f.seek(pos)
    done = 0
    while done < total:
        n = min(CHUNK, total - done)
        n512 = -(-n // 512) * 512
        buf = f.read(n512)[:n]
        h2.update(buf)
        done += n
        progress('Đang kiểm tra', done / total)
    if h2.hexdigest() != want:
        raise CardError('Đọc lại không khớp! Thử lại, hoặc đổi đầu đọc thẻ/cổng USB.')
    return want


def check_source(src):
    p = Path(src)
    if not p.is_file():
        raise CardError('Chưa chọn file nguồn.')
    if p.stat().st_size != FILE_SIZE:
        raise CardError(f'File nguồn dài {p.stat().st_size:,} byte, cần đúng {FILE_SIZE:,}.')


# ---------------------------------------------------------------- Windows: ổ đĩa
k32 = ctypes.windll.kernel32 if os.name == 'nt' else None


def is_admin():
    try:
        return bool(ctypes.windll.shell32.IsUserAnAdmin())
    except Exception:
        return False


def list_drives():
    """[(chữ ổ, nhãn, dung lượng GB)] của ổ rời (USB/thẻ)."""
    out = []
    mask = k32.GetLogicalDrives()
    for i in range(26):
        if not mask >> i & 1:
            continue
        root = f'{chr(65 + i)}:\\'
        if k32.GetDriveTypeW(root) != 2:     # DRIVE_REMOVABLE
            continue
        lab = ctypes.create_unicode_buffer(261)
        free = ctypes.c_ulonglong()
        total = ctypes.c_ulonglong()
        tf = ctypes.c_ulonglong()
        ok = k32.GetVolumeInformationW(root, lab, 261, None, None, None, None, 0)
        k32.GetDiskFreeSpaceExW(root, ctypes.byref(free), ctypes.byref(total), ctypes.byref(tf))
        out.append((root[:2], lab.value if ok else '', total.value / 1e9))
    return out


def open_volume(letter):
    GENERIC = 0xC0000000
    h = k32.CreateFileW(f'\\\\.\\{letter}', GENERIC, 3, None, 3, 0, None)
    if h in (-1, 0xFFFFFFFF, ctypes.c_void_p(-1).value):
        raise CardError(f'Không mở được ổ {letter} (cần chạy bằng quyền Administrator).')
    got = wintypes.DWORD()
    for code, what in ((0x90018, 'khóa'), (0x90020, 'ngắt kết nối')):
        if not k32.DeviceIoControl(h, code, None, 0, None, 0, ctypes.byref(got), None):
            k32.CloseHandle(h)
            raise CardError(f'Không {what} được ổ {letter}. Đóng mọi cửa sổ/ứng dụng đang dùng thẻ rồi thử lại.')
    import msvcrt
    fd = msvcrt.open_osfhandle(h, os.O_RDWR | os.O_BINARY)
    return os.fdopen(fd, 'r+b', buffering=0)


# ---------------------------------------------------------------- chạy
def run(target, src, progress, image=False):
    """target: chữ ổ ('E:') hoặc đường dẫn file ảnh thẻ. Trả về sha256."""
    check_source(src)
    if image:
        f = open(target, 'r+b')
        f.seek(0x1BE + 8)   # ảnh thẻ có MBR: lấy LBA bắt đầu của phân vùng 1
        start, = struct.unpack('<I', f.read(4))
        base = start * 512
    else:
        f = open_volume(target)
        base = 0
    try:
        pos, name = inspect(f, base)
        progress(f'Thấy file {name} trên thẻ, bắt đầu ghi…', 0)
        return transfer(f, pos, src, progress)
    finally:
        f.close()


def cli():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('--list', action='store_true')
    ap.add_argument('--drive')
    ap.add_argument('--image')
    ap.add_argument('--file')
    ap.add_argument('--yes', action='store_true')
    a = ap.parse_args()
    if a.list:
        for d in list_drives():
            print(f'{d[0]}  {d[1] or "(không nhãn)"}  {d[2]:.2f} GB')
        return
    if not a.file or not (a.drive or a.image):
        ap.error('cần --file và (--drive hoặc --image)')
    tgt = a.drive or a.image
    if not a.yes and input(f'Ghi {a.file} vào {tgt}? (go "yes") ') != 'yes':
        return

    def prog(msg, frac):
        print(f'\r{msg} {frac * 100:5.1f}%', end='', flush=True)
    try:
        print('\nsha256', run(tgt, a.file, prog, image=bool(a.image)))
        print('XONG')
    except CardError as e:
        sys.exit(f'\nLỖI: {e}')


# ---------------------------------------------------------------- giao diện
def gui():
    import tkinter as tk
    from tkinter import filedialog, messagebox, ttk

    root = tk.Tk()
    root.title('Nạp thẻ SD - Máy học từ S8')
    root.geometry('560x420')
    root.resizable(False, False)
    pad = {'padx': 12, 'pady': 4}

    ttk.Label(root, text='Nạp file từ điển vào thẻ nhớ', font=('Segoe UI', 14, 'bold')).pack(anchor='w', **pad)
    ttk.Label(root, text='Cắm thẻ vào đầu đọc thẻ, bấm "Làm mới", chọn đúng ổ của thẻ.',
              wraplength=520).pack(anchor='w', **pad)

    fr = ttk.Frame(root)
    fr.pack(fill='x', **pad)
    ttk.Label(fr, text='Ổ thẻ:').pack(side='left')
    drive = tk.StringVar()
    cb = ttk.Combobox(fr, textvariable=drive, state='readonly', width=38)
    cb.pack(side='left', padx=6)

    def refresh():
        items = [f'{l}  {n or "(không nhãn)"}  {g:.2f} GB' for l, n, g in list_drives()]
        cb['values'] = items
        drive.set(items[0] if items else '')
        status.set('' if items else 'Không thấy ổ USB/thẻ nào. Cắm thẻ rồi bấm Làm mới.')
    ttk.Button(fr, text='Làm mới', command=refresh).pack(side='left')

    ttk.Label(root, text='File sẽ nạp:').pack(anchor='w', **pad)
    which = tk.StringVar(value='vi')
    vi, gốc = HERE / 'Gres260909.bin', HERE / 'Gres260909_goc.bin'
    custom = {'path': ''}
    ttk.Radiobutton(root, text='Bản tiếng Việt (Gres260909.bin cạnh chương trình)', variable=which,
                    value='vi').pack(anchor='w', padx=24)
    ttk.Radiobutton(root, text='Bản gốc tiếng Trung (Gres260909_goc.bin) - để khôi phục', variable=which,
                    value='goc').pack(anchor='w', padx=24)
    row = ttk.Frame(root)
    row.pack(fill='x', padx=24)
    ttk.Radiobutton(row, text='File khác:', variable=which, value='custom').pack(side='left')
    lbl = ttk.Label(row, text='(chưa chọn)')

    def browse():
        p = filedialog.askopenfilename(filetypes=[('Bin', '*.bin'), ('Tất cả', '*.*')])
        if p:
            custom['path'] = p
            lbl.config(text=Path(p).name)
            which.set('custom')
    ttk.Button(row, text='Chọn…', command=browse).pack(side='left', padx=6)
    lbl.pack(side='left')

    bar = ttk.Progressbar(root, maximum=1000, length=520)
    bar.pack(**pad)
    status = tk.StringVar()
    ttk.Label(root, textvariable=status, wraplength=520, justify='left').pack(anchor='w', **pad)
    go = ttk.Button(root, text='NẠP VÀO THẺ')
    go.pack(pady=8)

    def source():
        return {'vi': vi, 'goc': gốc, 'custom': Path(custom['path'])}[which.get()]

    def prog(msg, frac):
        root.after(0, lambda: (bar.config(value=frac * 1000), status.set(f'{msg} {frac * 100:.0f}%')))

    def work(letter, src):
        try:
            sha = run(letter, src, prog)
            root.after(0, lambda: (status.set('XONG. Đã ghi và kiểm tra lại thành công.\nsha256 ' + sha[:32] + '…'),
                                   messagebox.showinfo('Xong', 'Đã nạp xong.\n\n1. Tháo thẻ an toàn (Eject).\n'
                                                       '2. Lắp thẻ vào máy.\n3. Giữ nút đỏ khoảng 15 giây để máy khởi động.')))
        except CardError as e:
            root.after(0, lambda: (status.set('LỖI: ' + str(e)), messagebox.showerror('Lỗi', str(e))))
        except Exception as e:  # noqa: BLE001
            root.after(0, lambda: (status.set(f'LỖI: {e}'), messagebox.showerror('Lỗi', str(e))))
        finally:
            root.after(0, lambda: go.config(state='normal'))

    def start():
        if not drive.get():
            messagebox.showwarning('Chưa chọn ổ', 'Hãy cắm thẻ và chọn ổ.')
            return
        letter = drive.get()[:2]
        src = source()
        try:
            check_source(src)
        except CardError as e:
            messagebox.showerror('File nguồn', f'{e}\n\n{src}')
            return
        if not messagebox.askyesno('Xác nhận',
                                   f'Ghi đè file từ điển trên ổ {drive.get()}\nbằng: {src.name}\n\n'
                                   'Chỉ vùng của file này bị thay, các dữ liệu khác trên thẻ giữ nguyên.\nTiếp tục?'):
            return
        go.config(state='disabled')
        bar.config(value=0)
        threading.Thread(target=work, args=(letter, src), daemon=True).start()

    go.config(command=start)
    refresh()
    root.mainloop()


if __name__ == '__main__':
    if len(sys.argv) > 1:
        cli()
    else:
        if os.name == 'nt' and not is_admin():
            ctypes.windll.shell32.ShellExecuteW(None, 'runas', sys.executable,
                                                '' if getattr(sys, 'frozen', False) else f'"{__file__}"', None, 1)
            sys.exit()
        gui()
