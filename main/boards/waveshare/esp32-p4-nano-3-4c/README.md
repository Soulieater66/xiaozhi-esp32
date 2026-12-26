Waveshare ESP32-P4-NANO + 3.4inch DSI round LCD (C), JD9365 + GT928.

# build trigger 2241
# zh-CN rebuild
# zhCN ok 0052
# zh via __main__ inject
# guard fix

## 3分钟自动熄屏 (2026-12-26)
- 空闲(无触摸/无语音交互)3分钟后背光关闭, 主机不关机
- 唤醒: 触摸屏幕 / 语音唤醒词 / BOOT按键, 1秒内恢复原亮度
- 亮度保存值不受熄屏影响(SetBrightness非permanent), 重启后正常点亮
- 语音交互中(监听/播报/配网/OTA等)保持亮屏

<!-- CI: selective build trigger 2026-12-26 -->
