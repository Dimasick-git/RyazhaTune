# RyazhTune

RyazhTune — это пользовательский модуль фоновой музыки для Nintendo Switch. Он позволяет пользователям воспроизводить собственные аудиофайлы во время игрового процесса и навигации по системе. Этот проект является форком оригинальной реализации sys-tune, расширенным дополнительными функциями для улучшения пользовательского опыта и управления конфигурацией.

[![Последний релиз](https://img.shields.io/github/v/release/Dimasick-git/RyazhaTune?display_name=tag&label=%D1%80%D0%B5%D0%BB%D0%B8%D0%B7&style=for-the-badge)](https://github.com/Dimasick-git/RyazhaTune/releases/latest)
[![Загрузки релизов](https://img.shields.io/github/downloads/Dimasick-git/RyazhaTune/total?label=%D0%B7%D0%B0%D0%B3%D1%80%D1%83%D0%B7%D0%BA%D0%B8&style=for-the-badge)](https://github.com/Dimasick-git/RyazhaTune/releases)
![Посещения README](https://visitor-badge.laobi.icu/badge?page_id=Dimasick-git.RyazhaTune&left_text=%D0%BF%D0%BE%D1%81%D0%B5%D1%89%D0%B5%D0%BD%D0%B8%D1%8F)

> Счётчик загрузок получает агрегированные данные GitHub Releases; счётчик посещений отображается внешним badge-сервисом и предназначен для наглядной публичной статистики.

## Возможности

- **Постоянные плейлисты**: Состояние плейлиста сохраняется при перезагрузках системы.
- **Функция автозапуска**: Настраиваемая автоматическая инициализация воспроизведения при запуске системы.
- **Режимы фильтрации по Title ID**: `Normal` / `Whitelist` / `Blacklist` с per-title настройками в оверлее.
- **Гибкая политика фокуса**: Global `Title Focus` + per-title `Custom Focus` (Play / Pause / Pass), включая отдельное поведение для HOME.
- **Мультиязычный UI**: Поддержка нескольких локалей и отдельный экран выбора языка (двухколоночный формат).
- **Поддержка аудиоформатов**: Встроенное декодирование форматов MP3, FLAC, WAV и WAVE.
- **Интеграция с оверлеем**: Бесшовное управление через интерфейс оверлея Tesla.
- **5-полосный эквалайзер**: Собственная реализация с единым live-тюнером из пяти вертикальных фейдеров (100 Гц, 300 Гц, 1 кГц, 3 кГц и 10 кГц), мгновенным применением и готовыми профилями. На фейдере `A` включает редактирование, `L/R` выбирает полосу, `↑/↓` меняет усиление, а `A` или `B` возвращает управление списку; поддерживается и вертикальная сенсорная регулировка. Переключатель назначения выбирает музыку RyazhTune (программный DSP) либо игру/систему (аппаратный EQ аналогового выхода ALC5639; HDMI в доке не поддерживается).

## Установка

1. Загрузите последний архив релиза (`.zip`) со страницы релизов репозитория.
2. Извлеките содержимое архива в корневой каталог SD-карты Nintendo Switch.
3. Разместите поддерживаемые аудиофайлы (MP3, FLAC, WAV) на SD-карте.
4. Запустите меню оверлея Tesla для управления воспроизведением и конфигурациями.

## Архитектура и компоненты

Проект состоит из нескольких основных компонентов:

- **sys-tune**: Основной фоновый системный модуль (sysmodule), отвечающий за декодирование и воспроизведение аудио через службу `audren`.
- **overlay**: Плагин оверлея Tesla (`.ovl`), предоставляющий графический пользовательский интерфейс для управления воспроизведением.
- **ipc**: Определения межпроцессного взаимодействия, облегчающие взаимодействие между оверлеем и системным модулем.
- **libtesla**: Встроенная библиотека пользовательского интерфейса для рендеринга интерфейса оверлея.
- **common**: Общие утилиты для управления конфигурацией (`minIni`), доступа к SD-карте и управления процессами.

## Конфигурация

Файлы конфигурации автоматически генерируются при первом использовании и хранятся в `/config/RyazhTune/`. Модуль использует `minIni` для анализа конфигурации.

- `config.ini`: Основные параметры конфигурации (автозапуск, громкость, перемешивание, повтор, язык, фильтрация по Title ID и секция `equalizer`).
- Секции `whitelist` / `blacklist` внутри `config.ini`: per-title флаги для режимов Whitelist/Blacklist.
- `saved_playlist.txt`: Состояние постоянного плейлиста.
- `play_source.txt`: Последний источник воспроизведения (`Playlist` или `Folder:<path>`).

### Поведение фильтрации (TuneMode)

- `Normal`: музыка не фильтруется по Title ID.
- `Whitelist`: музыка разрешена только для Title ID, включённых в `whitelist`.
- `Blacklist`: музыка запрещена для Title ID, включённых в `blacklist`.

## Сборка из исходного кода

### Предварительные требования

- [devkitPro](https://devkitpro.org/) с установленной группой пакетов `switch-dev`.
- Установленный GNU Make.
- Доступность команды `python3` в системном окружении.
- Убедитесь, что переменная окружения `DEVKITPRO` правильно настроена.

### Стандартная сборка

Для компиляции основных компонентов проекта (системного модуля и оверлея):

```bash
make all
```

Для создания архива с готовой структурой для установки:

```bash
make dist
```

### Расширенная сборка (Horizon-OC)

Для сборки с интеграцией изменений Horizon-OC и патчингом Atmosphere:

1. Запустите скрипт автоматической настройки:
   ```bash
   chmod +x setup_build_env.sh
   ./setup_build_env.sh
   ```
2. Скрипт автоматически склонирует необходимые репозитории (Atmosphere, Horizon-OC), применит патч `ldr_process_creation.cpp` и запустит процесс сборки.

## Благодарности

Этот проект основан на фундаментальной работе разработчиков оригинального sys-tune. Мы выражаем благодарность авторам оригинального репозитория и всему сообществу homebrew Nintendo Switch.

## Информация о версии

- **Текущая версия:** <!-- CURRENT_VERSION_START -->5.6.0<!-- CURRENT_VERSION_END -->
- **Статус:** Стабильный

## TODO

- Поддержка нескольких плейлистов (создание/переключение/сохранение отдельных наборов треков).

## Лицензия

Этот проект распространяется под лицензией GNU General Public License Version 2 (GPLv2). Полную информацию см. в файле `LICENSE`. Включенный компонент `libtesla` также распространяется под лицензией GPLv2.

<!--RYAZHENKA-ECOSYSTEM-->

## 🥛 Экосистема Ryazhenka

[![Ryazhenka CFW](https://img.shields.io/badge/Ryazhenka-CFW-c55a2b?style=for-the-badge&logo=nintendoswitch&logoColor=white)](https://github.com/Dimasick-git/Ryzhenka)
[![экосистема все проекты](https://img.shields.io/badge/%D1%8D%D0%BA%D0%BE%D1%81%D0%B8%D1%81%D1%82%D0%B5%D0%BC%D0%B0-%D0%B2%D1%81%D0%B5%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82%D1%8B-3e6b48?style=for-the-badge&logo=github&logoColor=white)](https://github.com/Dimasick-git/Ryzhenka#-экосистема)
[![Telegram сообщество](https://img.shields.io/badge/Telegram-%D1%81%D0%BE%D0%BE%D0%B1%D1%89%D0%B5%D1%81%D1%82%D0%B2%D0%BE-2CA5E0?style=for-the-badge&logo=telegram&logoColor=white)](https://t.me/Ryazhenkacfw)

**RyazhTune** — часть **Ryazhenka CFW**, раздел «🧩 Оверлеи и библиотека».

- **Использует:** [libryazhahand-deko](https://github.com/Dimasick-git/libryazhahand-deko).
- **Используется в:** [Switch Lite Rumble](https://github.com/Dimasick-git/Switch-lite-Rumble).
- Карта связей и все проекты — в [хабе Ryzhenka](https://github.com/Dimasick-git/Ryzhenka#-экосистема).

EN: part of the [Ryazhenka CFW](https://github.com/Dimasick-git/Ryzhenka) ecosystem for Nintendo Switch.

<!--/RYAZHENKA-ECOSYSTEM-->
