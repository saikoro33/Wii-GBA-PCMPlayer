# Wii-GBA PCM Player

WiiからJoyBus通信を利用して、ゲームボーイアドバンス（GBA）でPCM音声をストリーミング再生するプロジェクトです。

## 機能

- Wii側での再生音声の選択・制御
- GBAでの8192Hz・8bit・モノラルPCM再生
- ダブルバッファによるストリーミング再生

## 開発環境

- devkitPro
- devkitPPC / libogc（Wii）
- devkitARM / libgba（GBA）

## ビルド方法

```sh
make -C gba
make -C wii
```

## PCM音声の作成

FFmpegを使用して、音声ファイルを8192Hz・8bit・モノラルのRAW PCM形式に変換します。

```sh
ffmpeg -i input.mp4 -vn -af "volume=1.0" -ar 8192 -ac 1 -c:a pcm_s8 -f s8 output.pcm
```

## 使用方法

### 1. SDカードへの配置

WiiのSDカードに以下のファイルを配置します。

```text
sd:/
├── sounds/
│   └── *.pcm
├── gba/
│   └── pcm_player_mb.gba
└── apps/
    └── Wii-GBA-PCMPlayer/
        └── boot.dol
```

### 2. GBAの起動

[ gba-link-cable-rom-sender v1.2 ](https://github.com/FIX94/gba-link-cable-rom-sender)を使用し、`pcm_player_mb.gba` をGBAへマルチブート送信します。

### 3. Wii側の起動

Homebrew Channel（HBC）から `Wii-GBA-PCMPlayer` を起動します。

Wii側でPCMファイルを選択すると、JoyBus経由でGBAへ音声データが転送され、再生されます。