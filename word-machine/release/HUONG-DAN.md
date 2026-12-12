# Nạp từ điển tiếng Việt vào máy học từ S8

Thư mục này gồm:

| File | Dùng để |
|---|---|
| `NapTheSD.exe` | Chương trình nạp (portable, không cần cài) |
| `Gres260909.bin` | Từ điển đã Việt hóa (bản mới) |
| `Gres260909_goc.bin` | Bản gốc tiếng Trung, dùng để khôi phục |

Ba file phải nằm **cùng một thư mục**. Cần Windows 10/11.

## Nội dung bản Việt hóa

- Giao diện menu và tên sách/chương (1.487 tên) đã tiếng Việt, còn 65 tên sách giữ tiếng Trung.
- 8.400 từ thuộc các sách trên máy đã có nghĩa và câu ví dụ tiếng Việt (mỗi từ tối đa 5 nghĩa).
- Khoảng 28.500 từ chỉ có trong từ điển (không thuộc sách nào) vẫn còn nghĩa tiếng Trung. Nghĩa cụm từ trong sách (nhóm G) cũng chưa dịch.
- Phiên âm, từ và câu tiếng Anh, âm thanh giữ nguyên.

## Các bước nạp

1. Tắt máy, lấy thẻ TF 512 MB ra khỏi máy, cắm vào đầu đọc thẻ của máy tính.
2. **Nếu Windows hỏi "Bạn cần format ổ đĩa" thì bấm Cancel, không format.**
3. Chuột phải `NapTheSD.exe` ▸ chạy, bấm **Yes** ở hộp thoại quyền Administrator.
4. Bấm **Làm mới**, chọn đúng ổ của thẻ (chương trình chỉ liệt kê ổ USB/thẻ, không liệt kê ổ cứng). Kiểm tra dung lượng khoảng 0,5 GB.
5. Chọn **Bản tiếng Việt**, bấm **NẠP VÀO THẺ**, xác nhận.
6. Chờ khoảng 3–6 phút: ghi 100% rồi tự đọc lại kiểm tra 100%. Thấy thông báo "XONG" mới được rút.
7. Tháo thẻ an toàn (Eject), lắp vào máy, **giữ nút đỏ khoảng 15 giây** cho máy khởi động.

## Khôi phục bản gốc

Làm như trên nhưng chọn **Bản gốc tiếng Trung**.

## Vì sao không copy file bằng Explorer

Máy chỉ đọc đúng khi file `Gres260909.bin` nằm liền mạch bắt đầu từ cluster 5 của thẻ. Copy bằng Explorer làm file bị phân mảnh, kết quả là chữ trên màn hình thành các thanh đen. Chương trình này ghi thẳng từng sector vào đúng vị trí của file cũ, chỉ thay vùng của file đó và không đụng gì khác trên thẻ.

## Chương trình tự kiểm tra gì trước khi ghi

- Ổ là FAT32 và có file bắt đầu ở cluster 5 với kích thước đúng 464.781.312 byte.
- File đó liền mạch trên thẻ.
- File nguồn dài đúng 464.781.312 byte.

Nếu một điều kiện sai, chương trình dừng và báo lỗi mà không ghi gì.

## Sự cố

| Triệu chứng | Cách xử lý |
|---|---|
| "Không mở được ổ" hoặc "Không khóa được ổ" | Đóng Explorer đang mở thẻ, phần mềm diệt virus đang quét thẻ, rồi thử lại. Chạy bằng quyền Administrator. |
| "Không thấy file tài nguyên" | Thẻ đã bị format hoặc không phải thẻ của máy. Không dùng chương trình này; cần ảnh thẻ đầy đủ. |
| "File đang bị phân mảnh" | Thẻ từng bị copy file bằng Explorer. Cần ghi ảnh thẻ đầy đủ (liên hệ người build, ảnh nằm ở `translation/out/card-full.img`). |
| "Đọc lại không khớp" | Thử cổng USB hoặc đầu đọc thẻ khác, nạp lại. |
| Máy lên nhưng chữ thành thanh đen | Giữ nút đỏ 15 giây thêm lần nữa; nếu vẫn lỗi, nạp lại bản gốc rồi thử lại. |
| Hiện tiếng Trung ở một số từ | Bình thường: đó là các từ chưa dịch (xem "Nội dung" ở trên). |

## Dành cho người build lại

Dựng file từ bản dịch (lệnh này tạo đúng byte với `Gres260909.bin` ở đây):

```
cd word-machine/translation
python tools/build.py out/res_full.bin --in-place --trim-unused --max-senses 5
```

Mã nguồn chương trình nạp: `word-machine/sdtool/nap_the_sd.py`. Đóng gói lại:

```
pyinstaller --onefile --windowed --uac-admin --name NapTheSD nap_the_sd.py
```
