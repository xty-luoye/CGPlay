# CGPlay 1.0.9.01 · Windows x64

- [下载完整离线安装包](https://github.com/xty-luoye/CGPlay/releases/download/v1.0.9.01/CGPlay_Setup_1.0.9.01_full.exe)
- [从 1.0.9 完整版升级](https://github.com/xty-luoye/CGPlay/releases/download/v1.0.9.01/CGPlay_Update_1.0.9_to_1.0.9.01_win64.zip)

## 把模型动画和参考片放在一起看

从「文件 → 三维镜头检查」打开 ABC、FBX 或 OBJ。可用模型自带相机，也可单独载入相机文件，再与 MOV 并排、叠加或划像对比。用「对齐当前帧」校准起点，扫描全片后可直接跳到出框区间，并导出轨迹、逐帧统计和对比图。

安装后，把安装目录内的 `Examples/RobotReview.cgshot` 拖到播放器，试试机械臂动画与参考片对位。切换到 `RobotFBX.cgshot` 可对照 FBX 版本。镜头文件只记录相对路径和对位参数，移动时请保留配套素材。

## 通道、灯光和色彩

- 在「颜色」菜单中切换 RGB、单通道和 Alpha 背景，查找多层 EXR 的颜色层和数据层。
- 用「灯光混合台」独显或关闭灯光，逐层调整曝光，固定 A 方案与 B 方案划像比较，并保存调光配方。
- 调整 OCIO 输入、显示设备和视图变换。通过波形、取色、明暗警示和参考帧差异热图检查当前画面。

## 播放和素材整理

- 新增灵感板、字幕搜索、时间笔记、短时回看和定时暂停。灵感板支持导出拼图和离线网页。
- 调整设置界面和相关子菜单，减少高分辨率视频生成缩略图时的开销。
- 修复开启跳过片头或片尾时，正放、反放可能跳出 A/B 循环选区的问题。

## 使用与升级

建议优先使用完整安装包。仅 1.0.9 完整版可使用上述增量 ZIP。手动升级前请退出 CGPlay 和 QuickLook，备份安装目录，再保持压缩包内的路径解压并覆盖。可用 [SHA256SUMS.txt](https://github.com/xty-luoye/CGPlay/releases/download/v1.0.9.01/SHA256SUMS.txt) 核对下载文件。

三维检查需要 OpenGL 3.3。Alembic 支持 Ogawa 格式，复杂约束和仿真建议先烘焙。参考片按名义帧率对齐，变帧率素材请另行核对。轨迹来自模型投影，灯光混合用于当前帧预览。详见[镜头与色彩工具指南](https://github.com/xty-luoye/CGPlay/blob/v1.0.9.01/docs/SHOT_TOOLS_1.0.9.01.md)。
