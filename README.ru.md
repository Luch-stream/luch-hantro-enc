# luch-hantro-enc

Кодирование H.264 на видеокодере Rockchip RK3399 (VEPU2): внедеревная сборка
драйвера `hantro-vpu` из основной ветки Linux v6.18.29 с добавленным
H.264-кодером. В основной ветке RK3399 умеет только декодирование и JPEG.

Сделано для [Луча](https://github.com/Luch-stream/luch-linux): `luchd`
транслирует экран PinePhone Pro с частотой 60 кадров/с.

- Железо: RK3399 (PinePhone Pro, Pinebook Pro, RockPro64 и др.), проверено
  на PinePhone Pro. Остальные SoC драйвера работают как в основной ветке.
- Вход: NV12, NV12M, YUV420M, YUYV, UYVY, XRGB32, XBGR32 (RGB→YUV делает
  сам VPU, BT.601 или BT.709), MMAP и DMA-BUF, в том числе с бо́льшим шагом
  строки; поворот на 90° при чтении.
- Два интерфейса:
  - обычный stateful-кодер V4L2 (`V4L2_PIX_FMT_H264`, узел
    `rockchip,rk3399-vpu-enc-h264`): с ним работают `v4l2h264enc` из
    GStreamer, `h264_v4l2m2m` из FFmpeg и другие программы V4L2. SPS/PPS
    (с VUI) и управление битрейтом делает ядро; контролы битрейта (CBR/VBR),
    GOP, QP, профиля, уровня, принудительного ключевого кадра, режима
    заголовков; частота кадров через `S_PARM`, слив через `ENCODER_CMD`;
  - закрытый uAPI для Луча, описан в `driver/luch-h264e.h`: формат `LH64`,
    U8-контролы `LUCH_CID_H264E_PARAMS` и `LUCH_CID_H264E_FEEDBACK`; один
    слайс на кадр, SPS/PPS и битрейт — в пользовательском пространстве.
- Скорость: 8,3–8,8 мс на кадр 720x1440, 16,4 мс на 1920x1088.

Примеры:

```sh
gst-launch-1.0 videotestsrc num-buffers=300 ! \
    video/x-raw,format=NV12,width=1280,height=720,framerate=30/1 ! \
    v4l2h264enc extra-controls="c,video_bitrate=4000000" ! \
    h264parse ! mp4mux ! filesink location=out.mp4
ffmpeg -i in.mkv -pix_fmt nv12 -c:v h264_v4l2m2m -b:v 3M -an out.mp4
```

Установка (от root): `./install.sh install`, проверка `./install.sh status`,
откат `./install.sh uninstall`. Есть `dkms.conf`. Тесты: `tools/venc-check.sh`
(GStreamer, FFmpeg, `v4l2-compliance`, `LH64`), `tools/venc-test.c`,
`tools/h264e-test.c`.
Патчи для ядра ALT (`kernel-image-pine`) — в `alt-kernel/`.

Статус: stateful-узел проходит `v4l2-compliance`. uAPI `LH64` закрытый, в
основную ветку в таком виде не годится — там ждут
stateless-интерфейс кодеров V4L2 (пока RFC в linux-media).

Подробно — в [README.md](README.md). Лицензия GPL-2.0.
