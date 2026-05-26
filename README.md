# AbioticThirdPersonCpp

`Abiotic Factor` 的 UE4SS C++ 第三人称 mod 源码公开版。

这个目录只包含 mod 源码和最小构建文件，不包含游戏资源、不包含编译产物、不包含已部署 DLL/PDB，也不包含本地日志或编辑记录。

## 项目说明

这个 mod 的目标是给 `Abiotic Factor` 提供一个更可用的第三人称视角方案。

相对于早期的 Lua 相机原型版，DLL 版的核心区别是：

- 不只是改相机位置
- 额外实现了角色朝向和实际移动方向的解绑
- 角色可以独立转向，同时移动仍然按屏幕方向工作
- 公开源码版本已移除历史测试和调试探针，只保留发布版核心逻辑

这份仓库公开的是当前 C++ 版本的源码。

## 默认按键

- `F9`：开启或关闭第三人称
- `Ctrl+F5` / `Alt+F5`：让角色转向偏移增大或减小
- `Ctrl+Alt+F5`：重置角色转向偏移
- `Ctrl+F6` / `Alt+F6`：让相机更远或更近
- `Ctrl+Alt+F6`：重置相机距离
- `Ctrl+F7` / `Alt+F7`：让相机更靠侧面或更靠中间
- `Ctrl+Alt+F7`：重置相机侧向偏移
- `Ctrl+F8` / `Alt+F8`：让相机更高或更低
- `Ctrl+Alt+F8`：重置相机高度
- `Ctrl+Alt+F9`：重置相机距离、侧向偏移、高度和角色转向偏移

## 源码结构

- `CMakeLists.txt`：定义 `AbioticThirdPersonCpp` 这个 UE4SS C++ DLL 目标，并链接 `UE4SS` 和 `PolyHook_2`
- `include/AbioticThirdPersonCpp.hpp`：mod 主类声明，保存第三人称开关、相机参数、按键请求队列和 native detour 管理对象
- `src/AbioticThirdPersonCpp.cpp`：UE4SS mod 主逻辑，包括注册快捷键、切换第三人称、写入相机距离/偏移、重置参数，以及把按键请求转到游戏线程执行
- `include/NativeDetours.hpp`：底层 hook 封装接口，用来开关角色朝向修正和移动方向补偿
- `src/NativeDetours.cpp`：native detour 实现，hook `AAbioticCharacter::FaceRotation` 和 `APawn::AddMovementInput`，让角色朝向可以偏移，同时把移动方向重新映射到屏幕/控制器方向
- `src/dllmain.cpp`：UE4SS C++ mod 入口，导出 `start_mod` 和 `uninstall_mod`
- `LICENSE`：本项目原创代码的非商业授权
- `THIRD_PARTY_NOTICES.md`：第三方模板和依赖说明

## 编译 DLL

这个仓库只包含 mod 自己的源码，不能单独直接编译。你需要先准备好可用的 `UE4SSCPPTemplate` / `RE-UE4SS` 构建环境，并安装 Visual Studio 2022 C++ 工具链和 CMake。

推荐目录结构：

```text
UE4SSCPPTemplate/
  RE-UE4SS/
  MyCPPMods/
    AbioticThirdPersonCpp-public/
```

如果你的 `UE4SSCPPTemplate` 根 CMake 工程没有自动包含这个 mod，可以建一个临时外层 `CMakeLists.txt`：

```cmake
cmake_minimum_required(VERSION 3.22)
project(AbioticThirdPersonCppBuild)

add_subdirectory("path/to/UE4SSCPPTemplate/RE-UE4SS" "RE-UE4SS")
add_subdirectory("path/to/UE4SSCPPTemplate/MyCPPMods/AbioticThirdPersonCpp-public" "AbioticThirdPersonCpp-public")
```

然后执行：

```powershell
cmake -S path/to/temp-build-root -B path/to/temp-build-root/build -G "Visual Studio 17 2022"
cmake --build path/to/temp-build-root/build --config Game__Shipping__Win64 --target AbioticThirdPersonCpp
```

编译成功后会生成 `AbioticThirdPersonCpp.dll`。把它作为 UE4SS mod DLL 使用时，通常需要放到类似下面的位置，并改名为 `main.dll`：

```text
AbioticFactor/AbioticFactor/Binaries/Win64/ue4ss/Mods/AbioticThirdPersonCameraDll/dlls/main.dll
```

发布给普通玩家时通常只需要打包 `main.dll`、`enabled.txt` 和安装说明，`main.pdb` 不需要一起打包。

## 授权说明

本仓库中由 `AbioticThirdPersonCpp` 项目作者编写的原创代码，采用 `PolyForm Noncommercial 1.0.0` 授权。

这意味着：

- 允许查看、复制、修改和分发源码
- 允许用于个人研究、测试、学习、兴趣项目和非商业用途
- 不允许将本项目代码用于商业用途

这是一种 `source-available / noncommercial` 授权，不属于 OSI 定义下的 open source。

详细条款见 [LICENSE](./LICENSE)。

## 第三方说明

本项目结构和部分引导代码基于 `UE4SSCPPTemplate`。

相关第三方许可和说明见 [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md)。

## 免责声明

- 本仓库是非官方的玩家 mod 源码仓库
- 本仓库不包含任何游戏资源、模型、贴图、音频或其他官方内容
- `Abiotic Factor` 的游戏本体、名称、商标及相关权利归其各自权利人所有
- 使用、修改和分发本项目时，请自行确认是否符合游戏、平台和相关社区规则
