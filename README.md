# FPV Uhyliant — прошивка камери

Наша прошивка для камери дрона на SigmaStar SSC30KQ + IMX335 (16 МБ). Основа — OpenIPC на закріпленому коміті
(`openipc.lock`), відео — відкритий FPV-енкодер Waybeam (без Majestic), усе наше вже всередині.

План і рішення власника: `docs/OWN_FIRMWARE_PLAN_UA.md` у репозиторії станції
(`Uhilyant-gg/fpv-uhyliant-updates`).

## Що в образі

- Waybeam (HTTP API лише на `127.0.0.1`, станція говорить з ним через агента).
- `uhagent` — агент станції (статус, керування по IP, захист від втрат); джерело — `src/agent/uhagent.c` станції.
- Вхід лише SSH-ключами: пароля немає зовсім (`S50dropbear -s -g`, `root:*`). Ключ станції приходить через U-Boot env
  під час прошивки (`uh_keys`), ключі розробника — лише публічні частини в `usr/share/uhyliant/keys/`.
- Картинка в картинці: USB-камера (будь-яка UVC, також аналогова через UVC-карту захоплення) малою картинкою в
  правому верхньому куті того самого потоку; склеює сама камера (наш модуль у Waybeam, `uhyliant/waybeam`). Станція
  через агента: `GET /api/v1/pip` (стан), `?enabled=0|1`, `?swap=0|1|toggle`, `?size=15..50` (% ширини кадру).
  Драйвер USB-камер — модулями (`linux-uvc.fragment`, ядро +5 КБ), вантажиться `S60uhuvc`. На камері не перевірено.
- Сторож (`uhguard`), забування станції при ввімкненні (`S01uhforget`), WireGuard. Без NTP, ZeroTier, Majestic.
- WireGuard (`uhwg` + `S42uhwg`): камера сама дзвонить до хаба групи (ПК станції), тож працює за будь-яким CGNAT.
  Власний ключ камера робить на першому запуску (приватний не виходить з камери); що таке хаб — станція пише по SSH
  (`uhwg set`) або перед прошивкою в U-Boot env (`uh_wg`). Кілька адрес хаба (IPv4, IPv6, LAN): немає рукостискання
  20 с — пробує наступну. Стандартний OpenIPC-запуск WireGuard з env (`S98wireguard`) прибрано.

## Збірка

```sh
./build.sh                       # out/ssc30kq_uhyliant/: firmware.bin, пакет для sysupgrade, manifest.json
BOARD=ssc30kq_lite ./build.sh    # офіційний lite з того самого дерева (для порівняння)
```

Linux x86-64 (Ubuntu 24.04): `automake autotools-dev bc build-essential cpio curl file git libncurses-dev libtool
lzop make rsync unzip wget libssl-dev python3`. Перевірка образу: `tools/check_image.py` (розмір копії ≤ 7 МіБ,
склад, жодного пароля чи приватного ключа).

Ніколи не кладіть у цей репозиторій паролі чи приватні ключі.

## Випуски

Тег `v*` → CI збирає образ і кладе його в Releases цього репозиторію (позначка «тестова, на камері не перевірена»,
доки не пройде день тестів) разом із `SHA256SUMS`. Станція бере образ лише за закріпленим SHA-256.

## Знахідки

Що знайшли в OpenIPC і Waybeam (нікуди публічно не надсилаємо): [docs/FINDINGS_UA.md](docs/FINDINGS_UA.md).
