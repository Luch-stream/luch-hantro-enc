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
- Выход: один слайс H.264 (Annex B) на кадр. SPS/PPS и управление битрейтом
  — в пользовательском пространстве.
- uAPI закрытый, описан в `driver/luch-h264e.h`: формат `LH64`, U8-контролы
  `LUCH_CID_H264E_PARAMS` и `LUCH_CID_H264E_FEEDBACK`.
- Скорость: 8,3–8,8 мс на кадр 720x1440, 16,4 мс на 1920x1088.

Установка (от root): `./install.sh install`, проверка `./install.sh status`,
откат `./install.sh uninstall`. Есть `dkms.conf`. Тест: `tools/h264e-test.c`.
Патчи для ядра ALT (`kernel-image-pine`) — в `alt-kernel/`.

Статус: uAPI закрытый, в основную ветку в таком виде не годится — там ждут
stateless-интерфейс кодеров V4L2 (пока RFC в linux-media).

Подробно — в [README.md](README.md). Лицензия GPL-2.0.
