# StackChan 行情终端

把 **M5Stack StackChan（CoreS3）** 变成一个桌面炒股小终端：屏幕显示个股分时线、涨跌幅、账户当日/累计盈亏和仓位，
竖直舵机按盈亏做抬头/低头姿态。

一种形态是**独立版固件**：设备自己连 WiFi、自己拉腾讯行情、自己算盈亏，不需要电脑；
另外保留了 `gateway.py`（电脑网关，算好数据走 MQTT 推给设备）作为另一种玩法。

## 目录

```
stackchan-stock/
├─ firmware/                 独立版固件（PlatformIO，CoreS3）
│  ├─ platformio.ini
│  └─ src/main.cpp           配网 Web + 腾讯行情 + 盈亏计算 + 分时线 + 舵机姿态
├─ gateway.py                电脑网关：腾讯行情 → 盈亏 → MQTT 推送（requests + paho-mqtt）
├─ holdings.json             持仓/自选/现金样例（改这个文件）
└─ docs/使用说明.md           刷机、配网、日常操作、常见问题
```

## 独立版固件（推荐）

- 上电后进入 **配网模式**：手机连 `StackChan-Setup` 热点 → 打开 `192.168.4.1` → 填 WiFi、现金、持仓、自选。
- 连上 WiFi 后自己拉 `qt.gtimg.cn`（实时价）和 `web.ifzq.gtimg.cn`（分时），屏幕显示：
  - 顶部：代码 / 第几只 / 现价 / 涨跌幅
  - 中间：当日分时线（虚线是昨收价）
  - 三栏：当日盈亏、累计盈亏、仓位（切到自选股时显示 涨跌 / 涨幅）
  - 底部：总资产、现金、舵机状态
- 热点配网、改持仓（浏览器访问设备 IP）、长按屏幕 3 秒清除 WiFi 配置——详见 [`docs/使用说明.md`](docs/使用说明.md)。
- 编译：PlatformIO，板型 `m5stack-cores3`；`pio run -t upload --upload-port COMx`。

## 电脑网关版（gateway.py）

```powershell
pip install requests paho-mqtt
python gateway.py --dump     # 看一眼原始返回，校准字段
python gateway.py --once     # 拉一次，打印 JSON，不推
python gateway.py            # 循环推 MQTT（盘中 3 秒一次，非交易时段 60 秒一次）
```

改 `gateway.py` 顶部的 `MQTT_HOST` 为你局域网 broker 的 IP；持仓改 `holdings.json`。

`holdings.json` 里的 `stocks` 参与盈亏与仓位计算，`watch` 只看行情不计入总资产，持仓 + 自选合计最多 8 只。
仓库里的 `holdings.json` 是**示例数据**，换成你自己的即可（`cost` 用券商显示的摊薄成本，四位小数）。

### payload 结构

```json
{
  "ts": "2026-12-10 14:17:31",
  "total": {
    "asset": 110000.0, "cash": 10000.0, "mv": 100000.0, "cost": 95000.0,
    "pnl": 5000.0, "pnl_pct": 5.26, "asset_pct": 4.55,
    "day": 1200.0, "day_pct": 1.10, "position_ratio": 90.91
  },
  "stocks": [
    { "code": "600519", "name": "贵州茅台", "price": 1500.0, "pct": 1.10,
      "qty": 100, "cost": 1400.0, "mv": 150000.0, "pnl": 10000.0,
      "pnl_pct": 7.14, "day": 1650.0, "day_pct": 1.10, "weight": 90.91,
      "spark": [1490.0, 1495.0, 1500.0] }
  ],
  "mood": { "emotion": "happy", "tilt": -8.2, "sway": 1.1, "pressure": 12.27 }
}
```

- `pnl_pct` 相对投入成本；`asset_pct` 相对全部资产（含现金）；`position_ratio` = 股票市值 / 总资产；`weight` = 单只 / 总资产
- `spark` 是当日分时，已降采样到 60 点，可直接画折线

### 三层映射（mood）

| 字段 | 数据来源 | 驱动什么 |
|---|---|---|
| `emotion` | 当日涨跌幅 > +1% / 在 ±1% 内 / < −1% | 表情：happy / neutral / sad |
| `tilt` | 累计盈亏率 × 4 − 仓位压力，限幅 −30°~+15° | 俯仰舵机：亏得多就低头 |
| `sway` | 当日涨跌幅绝对值 + 仓位比例 | 水平舵机摆幅 |
| `pressure` | `max(0, 仓位−50%) × 30` | 仓位过半才有压力 |

## 注意

- **除权除息后必须改成本价**，否则浮盈整体偏移。
- 成本价含手续费摊薄，和按成交价算的会差几分钱，正常。
- 腾讯行情是公开接口，无 SLA、延迟 3~15 秒，只适合看个大概，**不可用于实际交易决策**。
- 独立版固件在交易时段外分时线是空的，只有收盘价；非交易时段接口也可能返回空数据。

## 许可

MIT