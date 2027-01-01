<meta charset="UTF-8">

# librime（移动端 / Android 定制维护版）

本仓库（[`LIPiston/librime`](https://github.com/LIPiston/librime)）基于官方上游 [`rime/librime`](https://github.com/rime/librime)（基线 `1.19.2` / `4e056fe1`）维护，**仅面向移动端（Android）使用**，主要服务于 [猞猁拼音 Android（`rime-lince-android`）](https://github.com/LIPiston/rime-lince-android)。主维护分支为 `master`，保留上游完整历史与 BSD 3-Clause 许可。

> 计划脱离 GitHub fork 网络独立维护，后续定期从上游 `rime/librime` 同步更新。桌面端与其他平台构建不在本仓库的主要验证范围内。

### 相对上游的移动端改动

- **旁路带权格解码器（`ScoredLatticeDecoder`）与私有 C ABI v1**：新增 `src/rime/gear/scored_lattice_decoder.{h,cc}` 与 `src/lince_scored_decode.{h,cc}`（导出 `lince_scored_decode_{abi_version,query,free}`），支持只读词典索引直遍、同音节多编辑、跨音节相邻换位、单词条 `phrase` 权重对齐及窄派生拼写过滤，不写入 `userdb`，不污染上游 `RimeApi`、`syllabifier` 或 `script_translator`。
- **Android 四 ABI SDK 构建与导出门禁**：位于 `downstream/android/` 与 `.github/workflows/android-sdk.yml`，从源码构建 `armeabi-v7a`、`arm64-v8a`、`x86`、`x86_64` 静态 SDK，并校验私有三符号完整导出。
- **一次性合入的 Android 下游补丁**：迁入 [`SandyYuR/librime`](https://github.com/SandyYuR/librime)（`zhongzhou`）的 9 笔补丁（合入提交 `8cefc433`），涵盖音节/编码栏、九键字面过滤、查询缓存、重映射保护、忘词刷新、冷启动配置指纹与学习事务等；来源记录见 [`downstream/manifest.json`](downstream/manifest.json) 与 [`downstream/README.zh-CN.md`](downstream/README.zh-CN.md)。

---

RIME: Rime Input Method Engine
===
![Build status](https://github.com/rime/librime/actions/workflows/commit-ci.yml/badge.svg)
[![GitHub release](https://img.shields.io/github/release/rime/librime.svg)](https://github.com/rime/librime/releases)
[![License](https://img.shields.io/badge/License-BSD%203--Clause-blue.svg)](https://opensource.org/licenses/BSD-3-Clause)

Rime with your keystrokes.

Project home
---
[rime.im](https://rime.im)

License
---
[The 3-Clause BSD License](https://opensource.org/licenses/BSD-3-Clause)

Features
===
  - A modular, extensible input method engine in cross-platform C++ code,
    built on top of open-source technologies
  - Covering features found in a large variety of Chinese input methods,
    either shape-based or phonetic-based
  - Built with native support for Traditional Chinese, conversion to Simplified
    Chinese and other regional standards via OpenCC
  - Rime input schema, a DSL in YAML syntax for fast trying out innovative ideas
    of input method design
  - Spelling Algebra, a mechanism to create variant spelling, especially useful
    for Chinese dialects
  - Support for chord-typing with a generic Qwerty keyboard

Install
===
Follow the instructions to build librime on platforms other than Linux:
  - [macOS](https://github.com/rime/librime/tree/master/README-mac.md)
  - [Windows](https://github.com/rime/librime/tree/master/README-windows.md)

Build dependencies
---
  - compiler with C++17 support
  - cmake>=3.25
  - libboost>=1.83
  - libleveldb
  - libmarisa
  - libopencc>=1.0.2
  - libyaml-cpp>=0.5
  - libgtest (optional)

Runtime dependencies
---
  - libboost
  - libleveldb
  - libmarisa
  - libopencc
  - libyaml-cpp

Build and install on Linux
---
```
make
sudo make install
```

Packaging status
---
[![Packaging status](https://repology.org/badge/vertical-allrepos/librime.svg?columns=4&minversion=1.10.0)](https://repology.org/project/librime/versions)

Frontends
===

Official:
  - [ibus-rime](https://github.com/rime/ibus-rime): IBus frontend for Linux
  - [Squirrel](https://github.com/rime/squirrel): frontend for macOS
  - [Weasel](https://github.com/rime/weasel): frontend for Windows

<!-- Sort in alphabetical order with :sort in vim -->
Community:
  - [ARIF](https://www.nongnu.org/arif/): frontend for Readline
  - [Hamster](https://github.com/imfuxiao/Hamster): frontend for iOS
  - [My RIME](https://github.com/LibreService/my_rime): frontend for web
  - [PIME](https://github.com/EasyIME/PIME): frontend for Windows
  - [Songyan](https://github.com/Suzukaa-a/songyan-android): frontend for Android
  - [Songyan](https://github.com/Suzukaa-a/songyan-ios): frontend for iOS
  - [Trime](https://github.com/osfans/trime): frontend for Android
  - [XIME](https://github.com/stackia/XIME): frontend for macOS
  - [YuyanIme](https://github.com/gurecn/YuyanIme): frontend for Android
  - [coc-rime](https://github.com/tonyfettes/coc-rime): frontend for Vim
  - [emacs-rime](https://github.com/DogLooksGood/emacs-rime): frontend for Emacs
  - [fcitx-rime](https://github.com/fcitx/fcitx-rime): Fcitx frontend for Linux
  - [fcitx5-android](https://github.com/fcitx5-android/fcitx5-android): frontend for Android
  - [fcitx5-macos](https://github.com/fcitx-contrib/fcitx5-macos): Fcitx5 frontend for macOS
  - [fcitx5-rime](https://github.com/fcitx/fcitx5-rime): Fcitx5 frontend for Linux
  - [fcitx5-ui.nvim](https://github.com/black-desk/fcitx5-ui.nvim): Fcitx5 frontend for Vim
  - [fcitx5.nvim](https://github.com/tonyfettes/fcitx5.nvim): Fcitx5 frontend for Vim
  - [pyrime](https://github.com/Freed-Wu/pyrime): frontend for Ptpython
  - [rabbit](https://github.com/amorphobia/rabbit): frontend for Windows
  - [rime.nvim](https://github.com/Freed-Wu/rime.nvim): frontend for Vim
  - [rime.vim](https://github.com/TSalmon3/rime.vim): frontend for Vim and Neovim
  - [rl_custom_rime](https://github.com/Freed-Wu/rl_custom_rime): frontend for Readline
  - [tmux-rime](https://github.com/Freed-Wu/tmux-rime): frontend for Tmux
  - [zsh-rime](https://github.com/Freed-Wu/zsh-rime): frontend for Zsh

Plugins
===
  - [librime-charcode](https://github.com/rime/librime-charcode) (Deprecated) Module that
    deals with character encoding; depends on boost::locale and ICU libraries
  - [librime-legacy](https://github.com/rime/librime-legacy) (Deprecated) Legacy module with
    GPL-licensed code
  - [librime-lua](https://github.com/hchunhui/librime-lua) Lua scripting
  - [librime-octagram](https://github.com/lotem/librime-octagram) Language model
  - [librime-predict](https://github.com/rime/librime-predict) Predict next word
  - [librime-proto](https://github.com/lotem/librime-proto) IPC using CapnProto

Related works
===
  - [plum](https://github.com/rime/plum): Rime configuration (recipe) installer
  - [combo-pinyin](https://github.com/rime/home/wiki/ComboPinyin): an innovative
    chord-typing practice to input Pinyin
  - [rime-essay](https://github.com/rime/rime-essay): the preset vocabulary
  - [SCU](https://github.com/neolee/SCU): Squirrel Configuration Utilities

Credits
===
We are grateful to the makers of the following open source libraries:

  - [Boost C++ Libraries](http://www.boost.org/) (Boost Software License)
  - [Google Test](https://github.com/google/googletest) (The 3-Clause BSD License)
  - [LevelDB](https://github.com/google/leveldb) (The 3-Clause BSD License)
  - [marisa-trie](https://github.com/s-yata/marisa-trie) (BSD 2-Clause License, LGPL 2.1)
  - [OpenCC](https://github.com/BYVoid/OpenCC) (Apache License 2.0)
  - [yaml-cpp](https://github.com/jbeder/yaml-cpp) (MIT License)

Contributors
===
  - [佛振](https://github.com/lotem)
  - [鄒旭](https://github.com/zouxu09)
  - [Weng Xuetian](http://csslayer.info)
  - [Chongyu Zhu](http://lembacon.com)
  - [Zhiwei Liu](https://github.com/liuzhiwei)
  - [BYVoid](http://www.byvoid.com)
  - [雪齋](https://github.com/LEOYoon-Tsaw)
  - [瑾昀](https://github.com/kunki)
  - [osfans](https://github.com/osfans)
  - [jakwings](https://github.com/jakwings)
  - [Prcuvu](https://github.com/Prcuvu)
  - [hchunhui](https://github.com/hchunhui)
  - [Qijia Liu](https://github.com/eagleoflqj)
  - [WhiredPlanck](https://github.com/WhiredPlanck)
