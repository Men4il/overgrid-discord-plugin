# Overgrid Discord Companion Bridge (опционально для Vencord)

Плагин **Discord Voice & Stream** для Overgrid работает **из коробки на чистом Discord** через:
- **Discord Local RPC** (`\\.\pipe\discord-ipc-0`) — микрофон, звук, громкость, участники, индивидуальная громкость, пинг, смена каналов.
- **CoreAudio WASAPI** — управление общей громкостью Discord с нулевой нагрузкой на CPU.
- **Windows UI Automation** — запуск и остановка демонстрации экрана/приложения на чистом Discord.

Если вы используете **Vencord**, вы можете дополнительно подключить этот однофайловый userplugin (`index.ts`), который подключается строго локально к `ws://127.0.0.1:17492` и даёт:
- Мгновенный запуск демонстрации **любого монитора или приложения в 1 клик без переключения фокуса на окно Discord**.
- Автоматическое подключение **без настройки Client ID / Secret в Discord Developer Portal**.
- Полный список всех серверов и голосовых каналов со счётчиками участников в реальном времени.

## Установка в Vencord (Dev-сборка)
1. Скопируйте папку `vencord-overgrid-bridge` в `src/userplugins/overgridBridge`.
2. Пересоберите Vencord (`pnpm build && pnpm inject`).
3. Включите плагин **OvergridBridge** в настройках Vencord — виджет Overgrid автоматически переключится в режим `Bridge активен`.
