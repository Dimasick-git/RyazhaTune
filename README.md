# RyazhTune

RyazhTune — sysmodule фоновой музыки для Nintendo Switch с оверлеем Tesla. Он воспроизводит аудиофайлы с SD-карты во время запуска игр и работы с системой. Проект основан на sys-tune и включает настройки воспроизведения, фильтрацию по Title ID и сохранение плейлистов.

[![Последний релиз](https://img.shields.io/github/v/release/Dimasick-git/RyazhaTune?display_name=tag&label=%D1%80%D0%B5%D0%BB%D0%B8%D0%B7&style=for-the-badge)](https://github.com/Dimasick-git/RyazhaTune/releases/latest)
[![Загрузки релизов](https://img.shields.io/github/downloads/Dimasick-git/RyazhaTune/total?label=%D0%B7%D0%B0%D0%B3%D1%80%D1%83%D0%B7%D0%BA%D0%B8&style=for-the-badge)](https://github.com/Dimasick-git/RyazhaTune/releases)

## Возможности

- Воспроизведение MP3, FLAC и WAV-файлов; управление через оверлей Tesla.
- Встроенная обложка текущего трека и размытый фон из неё. Показ можно отключить в настройках плеера.
- Автозапуск воспроизведения и настройки поведения при переходе между HOME, играми и другими состояниями системы.
- Сохранение до пяти плейлистов между перезапусками.
- Режимы фильтрации игр по Title ID: `Normal`, `Whitelist` и `Blacklist`; настройки для отдельных игр задаются в оверлее.
- Глобальная политика фокуса `Title Focus` и настройки `Custom Focus` для отдельных игр (`Play`, `Pause` или `Pass`), в том числе отдельное поведение для HOME.
- Интерфейс на нескольких языках с отдельным экраном выбора языка.
- Пятиполосный эквалайзер с полосами 100 Гц, 300 Гц, 1 кГц, 3 кГц и 10 кГц, профилями и регулировкой во время воспроизведения. Нажмите `A` на эквалайзере для редактирования, `L/R` для выбора полосы, `↑/↓` для изменения усиления и `A` или `B` для выхода из режима редактирования; полосы также можно регулировать касанием. Эквалайзер можно назначить на музыку RyazhTune (программный DSP) или на игру/систему (аппаратный EQ аналогового выхода ALC5639). Аппаратный EQ не обрабатывает звук HDMI в док-станции.

## Установка

1. Скачайте последний `.zip` со [страницы релизов](https://github.com/Dimasick-git/RyazhaTune/releases/latest).
2. Распакуйте архив в корень SD-карты Nintendo Switch, сохранив каталоги `atmosphere`, `config` и `switch`.
3. При обновлении не заменяйте существующий `/config/RyazhTune/config.ini`, если хотите сохранить настройки.
4. Выполните полный перезапуск Atmosphère. Откройте оверлей RyazhTune через меню Tesla, выберите папку или аудиофайлы на SD-карте и начните воспроизведение.

## Архитектура и компоненты

- `RyazhTune`: фоновый sysmodule, декодирование и воспроизведение аудио через службу `audren`.
- `overlay`: оверлей Tesla (`.ovl`) для управления воспроизведением и настройками.
- `ipc`: интерфейс взаимодействия оверлея с sysmodule.
- `libtesla`: библиотека интерфейса оверлея.
- `common`: общие модули конфигурации (`minIni`), доступа к SD-карте и управления процессами.

## Конфигурация

Основные настройки хранятся в `/config/RyazhTune/config.ini`; релизный архив содержит начальный файл конфигурации. В нём находятся параметры автозапуска, громкости, перемешивания, повтора, языка, режима фильтрации и эквалайзера. Списки Title ID записываются в секции `[whitelist]` и `[blacklist]`.

Состояние плейлистов сохраняется в каталоге `/config/RyazhTune/` (`saved_playlist*.txt`); активный плейлист и источник воспроизведения хранятся в `active_playlist.txt` и `play_source.txt`.

### Режимы фильтрации (TuneMode)

- `Normal`: воспроизведение не фильтруется по Title ID.
- `Whitelist`: воспроизведение разрешено только для игр, включённых в `[whitelist]`.
- `Blacklist`: воспроизведение отключено для игр, включённых в `[blacklist]`.

## Сборка из исходного кода

### Требования

- [devkitPro](https://devkitpro.org/) с установленной группой пакетов `switch-dev`.
- GNU Make и `python3`; переменная окружения `DEVKITPRO` должна указывать на каталог devkitPro.
- Доступ к репозиторию `libryazhahand-deko`: сборка оверлея получает из него закреплённую ревизию.

### Сборка

Соберите sysmodule и оверлей:

```bash
make all
```

Чтобы собрать установочный архив из результатов сборки:

```bash
make dist
```

## Благодарности

RyazhTune основан на работе разработчиков оригинального sys-tune. Благодарим авторов проекта и сообщество homebrew Nintendo Switch.

## Лицензия

Проект распространяется по лицензии GNU General Public License Version 2 (GPLv2). Подробности приведены в файле [`LICENSE`](LICENSE). Включённый компонент `libtesla` также распространяется по GPLv2.

<!--RYAZHENKA-ECOSYSTEM-->

## Экосистема Ryazhenka

[![Ryazhenka CFW](https://img.shields.io/badge/Ryazhenka-CFW-c55a2b?style=for-the-badge&logo=nintendoswitch&logoColor=white)](https://github.com/Dimasick-git/Ryzhenka)
[![экосистема все проекты](https://img.shields.io/badge/%D1%8D%D0%BA%D0%BE%D1%81%D0%B8%D1%81%D1%82%D0%B5%D0%BC%D0%B0-%D0%B2%D1%81%D0%B5%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82%D1%8B-3e6b48?style=for-the-badge&logo=github&logoColor=white)](https://github.com/Dimasick-git/Ryzhenka#-экосистема)
[![Telegram сообщество](https://img.shields.io/badge/Telegram-%D1%81%D0%BE%D0%BE%D0%B1%D1%89%D0%B5%D1%81%D1%82%D0%B2%D0%BE-2CA5E0?style=for-the-badge&logo=telegram&logoColor=white)](https://t.me/Ryazhenkacfw)

**RyazhTune** — часть **Ryazhenka CFW**, раздел «Оверлеи и библиотека».

- **Использует:** [libryazhahand-deko](https://github.com/Dimasick-git/libryazhahand-deko).
- **Используется в:** [Switch Lite Rumble](https://github.com/Dimasick-git/Switch-lite-Rumble).
- Карта связей и список проектов доступны в [хабе Ryzhenka](https://github.com/Dimasick-git/Ryzhenka#-экосистема).

EN: part of the [Ryazhenka CFW](https://github.com/Dimasick-git/Ryzhenka) ecosystem for Nintendo Switch.

<!--/RYAZHENKA-ECOSYSTEM-->
