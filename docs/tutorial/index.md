---
layout: home

hero:
  name: "OBS for Android"
  text: "手机与平板上的专业导播台"
  tagline: "基于 OBS Studio 33.0.3 · MediaCodec 零拷贝 · SRT / RIST / WHIP / HLS 全协议推流 · obs-websocket 与 Lua 脚本"
  image:
    src: /obs-logo.png
    alt: OBS for Android Logo
  actions:
    - theme: brand
      text: 快速入门
      link: /quick-start/download-and-install
    - theme: alt
      text: 第一次直播
      link: /quick-start/first-stream
    - theme: alt
      text: 完整目录
      link: /README

features:
  - icon: ⚡
    title: MediaCodec 零拷贝硬编
    details: 支持 H.264 / HEVC / AV1 / VP9 硬件编码与 GPU Surface 直连输入，支持 CBR / VBR / CQ 与智能软编回退。
  - icon: 📱
    title: 手机与平板自适应布局
    details: 平板大屏展开完整多停靠栏，手机横屏自动切换紧凑模式，支持分屏、自由小窗与工作室模式。
  - icon: 🎮
    title: 屏幕采集与单应用录制
    details: 基于 MediaProjection GPU 零拷贝采集与系统音频内录，Android 14+ 支持共享单个应用并自适应尺寸。
  - icon: 💬
    title: 安卓浏览器透明弹幕
    details: 内置系统 WebView 渲染源，支持透明背景叠加、本地 HTML、自定义 CSS、单指触控交互与音频进混音器。
  - icon: 🎥
    title: UVC 采集卡与 Camera2 GPU 直通
    details: 支持 USB 3.0 UVC 采集卡（含 H.264/HEVC 硬解、帧平滑与 UAC 自动伴音）、内置 Camera2 GPU 零拷贝与 60+ fps 高速变焦采集。
  - icon: 🌈
    title: 多协议推流、外接投影与自动化
    details: 进程内封装支持 SRT / RIST / WHIP / HLS 推流与全容器录制重封装，内置外接 HDMI/DP 投影、NDI®、obs-websocket 与 Lua 脚本。
---
