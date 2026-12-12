# 打包与发布

`asuka build` 会在应用目录（或你指定的目录）下，为某个平台制作发布构建，输出到该目录的 `dist` 中。它会预先编译应用，再用平台自己的编译器为该平台做优化构建：交付出去的东西里没有解释器；[`@debug`](language/control-flow.md#开发构建的代码) 为 false，所以只用于开发的代码不会包含在里面。`asuka publish` 则负责上传：把 iOS 和 Android 构建传到各自的应用商店，也就是 TestFlight 和 App 审核，或者 Google Play 的某个轨道（见[发布到应用商店](#发布到应用商店)）；把桌面构建的已签名更新传到 GitHub Releases 或 S3 存储桶，已安装的应用会从那里自动更新（见[自动更新](#自动更新)）。

| `--target` | 产物（位于 `dist`） | 构建环境 | 如何交到用户手里 |
|---|---|---|---|
| `ios` | `<Name>.ipa`，已为 App Store 签名 | 装有 Xcode 的 Mac | TestFlight、App Store（`asuka publish`） |
| `android` | `<Name>.aab`，用你的上传密钥签名 | 装有 JDK、Android SDK 和 NDK 的任意系统 | Google Play（`asuka publish`） |
| `mac` | `darwin-<arch>/`：`<Name>.app` 及其 `.zip` 和 `.dmg`（Apple 芯片；`--arch amd64`：Intel）；或 `.pkg`（`--appstore`） | 装有 Xcode 命令行工具的 Mac | 签名并公证后的 `.dmg` 或 `.zip`；Mac App Store |
| `windows` | `windows-<arch>/`：`<Name>/`（内含 `.exe` 及其资源）、安装程序（`-setup.exe`）、文件夹的 `.zip`、`.msi`（`--package msi`）以及 `.msix`（`--package msix`） | 装有 clang 的 Windows，或装有 Zig 的任意系统 | 安装程序、`.zip`；MSI 由 IT 部门部署；MSIX 可以上架 Microsoft Store，也可以旁加载 |
| `linux` | `linux-<arch>/`：一个安装前缀目录、一个 `.tar.gz`、一个 `.deb`、一个 `.rpm`（用你的 OpenPGP 密钥签名）、一个 AppImage、一个 Flatpak（清单；装了 flatpak-builder 时还有 `.flatpak` 包） | 装有 C 编译器的 Linux，或装有 Zig 的任意系统 | `.deb`、`.rpm`、AppImage、`.tar.gz`、Flatpak；apt 和 dnf 软件源（`asuka publish --repo`） |
| `web` | `web/`，一个静态网站 | 装有 Zig 的任意系统 | 任意 Web 服务器或 CDN |

不加 `--target` 时，在 Mac、Windows PC 或 Linux 机器上会为当前这台电脑构建。构建使用平台的编译器（Apple 平台用 Xcode 的，Android 用 NDK 的，Windows 和 Linux 用系统的）；[Zig](https://ziglang.org/download) 用来为 Web 构建，以及在其他系统上为 Windows 和 Linux 构建（设置 `ASUKA_CC=zig` 则在所有地方都用它）。桌面构建里有什么，见[桌面端](desktop.md#桌面应用是怎么构成的)。

## asuka.toml

```toml
name = "Notes"
id = "com.example.notes"
version = "1.2"
build = 7
icon = "icon.png"

[ios]
team = "ABCDE12345"

[android]
keystore = "upload.jks"
keyAlias = "upload"
```

所有键都是可选的；[asuka.toml 参考](asuka-toml.md) 列出了全部的键及其类型和默认值。下面这些对每个平台都生效：

- `name` 是应用的名称：显示在图标下方和 Mac 的菜单栏里，也是 Windows 上的窗口标题、Linux 启动器里显示的名字以及网页的标题。构建产物的文件名也取自它（`Notes.app`、`Notes.exe`）。默认使用目录名。
- `id` 在 iOS 和 Mac 上是 bundle ID；在 Android 和 Linux 上是 application ID（Linux 的 desktop 文件、图标和 D-Bus 名称都用它）；在 Windows 上是 AppUserModelID（通知要用到它）。默认是 `dev.asuka.<directory>`。
- `version` 是用户看到的版本号（默认 `1.0`）；`build` 是已上传构建的序号，每次上传都必须递增（默认 1）。不过 `asuka publish` 会自动把每个构建编号为商店中现有最大编号之后的下一个，所以 `build` 只是起始值。在 Windows 上，二者组成 `.exe` 的文件版本（版本 1.2、构建 7 对应 `1.2.0.7`）；在 Linux 上则是 metainfo 中的 release。
- `icon` 是一张 1024×1024 的正方形 PNG，用于 iOS 时不能有透明区域。每个平台的构建会自动生成该平台需要的各种尺寸：iOS 上是 asset catalog，Android 上是启动器图标，Mac 上是 `.icns`，Windows 上是嵌入 `.exe` 的 `.ico`，Linux 上是 hicolor 主题下 16 到 512 像素的各尺寸图标，Web 上则是 manifest 中的图标、favicon 以及 iOS 主屏幕图标。写成 `[icon]` 表时，还能为 Android 的自适应图标提供单独的图层和主题图标（Android 13），为 iOS 提供深色和着色图标（iOS 18）：见 [icon](asuka-toml.md#icon)。
- `accent` 是应用的强调色，格式为 `"#rrggbb"`。它在 iOS 上是 tint 色；在 Android 上是 Material 3 配色方案的种子色；在 Mac 上是 `Accent`、填充按钮和链接的颜色（AppKit 自带的控件仍然使用用户选择的强调色）；在 Windows 上代替系统强调色，作为控件的强调色；在 Linux 上是 libadwaita 的强调色；在 Web 上是页面的强调色以及 manifest 的 `theme_color`。不设置时，各平台使用各自的默认强调色。
- `scheme` 让应用可以通过 `myapp://` 这样的 URL 打开，支持 iOS、Android、Mac（`CFBundleURLTypes`）、Linux（desktop 文件中的 `x-scheme-handler`）和 Windows（应用启动时在 `HKEY_CURRENT_USER\Software\Classes` 下为当前用户注册）。`links` 则让指向你自己域名的 https 链接也能打开应用（即 universal links 和 App Links，仅限 iOS 和 Android）。这些 URL 都由 `onOpenURL` 接收。
- `fileTypes` 是应用能打开的文件类型，打开的文件由 `onOpenFiles` 接收：

  ```toml
  [[fileTypes]]
  name = "Markdown Document"
  extensions = ["md", "markdown"]
  role = "viewer"

  [[fileTypes]]
  name = "Notes Document"
  extensions = ["note"]
  icon = "note.png"
  ```

  `extensions` 是必填项；`name` 默认是第一个扩展名的大写形式加上 "Document"。对于 Asuka 认识的扩展名（md、txt、json、csv、pdf、png、jpg……），`mimeTypes` 和 `uti` 默认采用系统对它的叫法；其他扩展名则视为应用自有的类型：`application/x-<app>-<ext>` 和 `<id>.<ext>`，在 Mac 和 iOS 上会被导出（exported），在 Linux 上会为 shared-mime-info 定义，并且应用会成为这类文件的默认打开方式。`conformsTo` 是导出或导入的类型所遵循的 UTI（默认 `public.data`、`public.content`）；`role` 取 `editor`（默认）或 `viewer`；`icon` 是一张正方形 PNG，在 Mac、Windows 和 Linux 上用作这类文件的图标。各平台的声明方式如下：Mac 和 iOS 写在 Info.plist 中（`CFBundleDocumentTypes`，iOS 上支持原地打开文档）；Android 声明为 intent filter；Windows 在应用启动时为当前用户注册（每种类型一个 ProgID，扩展名的 `OpenWithProgids`，图标打包在 `.exe` 中）；Linux 写在 desktop 文件的 `MimeType` 和 `share/mime/packages/<id>.xml` 中（解压 `.tar.gz` 后需要运行 `update-mime-database` 和 `update-desktop-database`；`.deb`、`.rpm` 和 Flatpak 会自动完成这一步）；Web 写在 manifest 的 `file_handlers` 中（仅限 Chromium 里已安装的应用）。
- `singleInstance` 默认为 `true`：在 Windows 和 Linux 上，设置了 `id` 的应用只会运行一个实例。再次启动时，新进程会把参数交给正在运行的实例（由 `onSecondInstance` 接收，其中的文件交给 `onOpenFiles`），然后自行退出。设为 `false` 则每启动一次就运行一个新实例。Mac 上则无论如何都只运行一个实例。

按平台划分的键：

- `ios.*` 用于 iOS 构建（见 [iOS](#ios)）；`ios.team` 同时也是 Mac 构建所用的团队，`ios.usage` 里的用途说明也会写进 Mac 的 Info.plist。
- `android.*` 用于 Android 构建（见 [Android](#android)）。
- `mac.profile` 是 Mac 构建的描述文件（provisioning profile），`mac.appStoreProfile` 是 Mac App Store 构建的描述文件；`mac.packages` 决定用哪些形式分发，详见 [macOS](#macos)。
- `linux.*` 决定 Linux 构建的 desktop 文件、AppStream metainfo 和软件包的内容，以及生成哪些软件包，详见 [Linux](#linux)。
- `web.vapidPublicKey` 是应用服务器的 VAPID 公钥，供 Web 上的 `platform/push` 使用（即 Web Push，见 [Web](web.md#platformpushweb-push)）。
- Windows 构建只需要上面那些通用的键；它的签名证书通过环境变量提供（见 [Windows](#windows)）。

下面这些用于手机和平板：

- `orientations`：`portrait`、`landscape`（默认两者都支持），只对手机生效。在 iPad 上，应用总是支持所有方向，因为分屏浏览（Split View）、侧拉（Slide Over）和台前调度（Stage Manager）都要求如此；同样，Android 16 在平板和折叠屏设备上也会忽略这项设置。
- `ios.iphoneOnly` 让应用不支持 iPad。默认情况下，应用同时也是 iPad 应用，用户把窗口调成多大都能适应；在 Android 上，应用可以调整大小，以适应分屏和桌面窗口。因此布局时请依据 `environment()` 的 `width` 和 `height`，它们是窗口的尺寸，而不是设备的尺寸。
- `shareTarget` 让应用出现在其他应用的分享面板里：设为 `true` 可以接收文本和链接，设为 `{types = ["text", "image/*"], max = 10}` 这样的表还能接收文件（见[设备](device.md#接收其他应用的分享onshare)）；分享过来的内容由 `onShare` 接收。在 iOS 上，它是应用里的一个分享扩展，有自己的 bundle ID（应用的 ID 加上 `.share`）。
- `splash` 是启动屏：`{image = "logo.png", size = 96, background = "#ffffff", darkBackground = "#000000"}`（见[设备](device.md#启动屏platformsplash)）。
- `widgets` 是应用的主屏幕小组件，`shortcuts` 是应用提供给 Siri、Spotlight 和启动器的快捷操作（见[设备](device.md#主屏幕小组件platformwidget)）。小组件扩展有自己的 bundle ID（应用的 ID 加上 `.widgets`）：发布时也要为它准备描述文件，可以用 `ios.widgetProfile` 指定。
- `android.googleServices` 是 Firebase 项目的 `google-services.json`，供 `platform/push` 使用；`android.mapsKey` 是 Google Maps Platform 的 API 密钥，供 `platform/maps` 使用。
- `ios.usage` 提供访问受保护资源时的用途说明（`NSCameraUsageDescription` 等，Mac 也会用到）；`ios.infoPlist` 向 Info.plist 添加任意类型的键；`ios.entitlements` 添加 entitlements（App Groups、钥匙串共享、关联域名）；`ios.backgroundModes` 向 `UIBackgroundModes` 追加条目（例如 `"audio"`，用于锁屏时录音和播放）；`android.permissions` 用来添加权限，`android.manifest` 则向清单添加元素和属性。见 [ios](asuka-toml.md#ios) 和 [android](asuka-toml.md#android)。

应用导入的包会自动带上它们需要的权限和用途说明：`platform/camera` 带上相机的，`platform/location` 带上定位的。不过默认的说明比较笼统，最好在 `ios.usage` 里写上你自己的。有些包还要求在 App ID 上开启相应的能力（capability）：`platform/push` 需要 Push Notifications，`platform/appleauth` 需要 Sign in with Apple，`platform/integrity` 需要 App Attest，`platform/agerange` 需要 Declared Age Range，`platform/icloud` 需要 iCloud 及其容器。在 developer.apple.com 上开启之后，重新生成描述文件即可。`asuka build --target ios`（以及 `--target mac`）会告诉你描述文件缺了哪些能力。

## 变体与构建常量

一个应用往往要发布成好几个版本：连接 staging 服务器的开发版、给测试者的 beta 版，还有正式版。每个版本都是 `asuka.toml` 里的一个[变体](asuka-toml.md#variants)，也就是一张 `[variant.<name>]` 表，里面只写它要改的键；用 `--variant <name>` 构建出来的就是那个版本：

```toml
name = "Notes"
id = "com.example.notes"
icon = "icon.png"

[defines]
API_URL = "https://api.example.com"

[variant.staging]
name = "Notes Staging"
idSuffix = ".staging"
icon = "icons/staging.png"

[variant.staging.defines]
API_URL = "https://staging.example.com"

[variant.staging.ios]
profile = "Notes Staging App Store"
```

```sh
asuka build --target ios --variant staging        # dist/staging/Notes Staging.ipa
asuka publish --target android --variant staging --track internal
asuka build --target ios                          # 正式版，使用文件本身的键
```

拥有自己 ID 的变体（`idSuffix`，或者单独写的 `id`）就是一个独立的应用：它和其他变体并排安装，主屏幕上各有各的图标和名称，数据也各自独立。应用商店同样把它当作另一个应用：你需要在 App Store Connect 和 Google Play 里为它单独建一个应用，准备它自己的 App ID 和描述文件（在它的表里写 `ios.profile`），以及它自己的 Firebase 应用。它的构建产物放在 `dist/<name>` 里，和其他变体分开。在 CI 中，`ASUKA_VARIANT=staging` 可以为一个任务里的所有命令指定变体。

`--variant` 不是 `--profile`。`asuka build --profile` 指定的是用来给构建签名的 iOS 或 Mac 描述文件；变体则是同一个应用的另一种构建方式，它的表里可以连同其他设置一起写上自己的描述文件。

程序用 [`@define`](language/control-flow.md#构建给出的值) 读取构建给出的常量：先是 asuka.toml 的 [`[defines]`](asuka-toml.md#defines)，变体的值覆盖在它之上，单次构建的 `--define KEY=VALUE` 又覆盖在这两者之上：

```sh
asuka build --target android --define API_URL=https://pr-42.example.com
```

这些常量会被编译进应用，而任何人都可以拆开应用查看：服务器地址或公开的密钥可以放进去，机密不行。构建本身需要的机密（签名密钥、上传密钥的密码）通过[环境变量](asuka-toml.md#环境变量)提供；应用需要的机密则留在你的服务器上，由应用去请求。

## iOS

```sh
asuka build --target ios
```

这条命令会生成一个为 App Store 签名的 `.ipa`：其中是应用本身，只链接它用到的系统框架（WebKit、AVKit 等，取决于应用导入的包和显示的元素）。签名使用团队的分发证书（在你的钥匙串里，来自 Xcode 的 Accounts 设置）和对应应用 ID 的描述文件：优先用 `ios.profile` 或 `--profile` 指定的那个，否则从已安装的描述文件中挑选最匹配的。加上 `--distribution ad-hoc` 或 `development` 则改为针对描述文件中登记的设备签名；`--simulator` 会生成一个未签名的 `.app`，供 iOS 模拟器使用。

使用了 `platform/sqlite` 的应用，SQLite 会和应用的其余部分一样编译进应用：应用旁边没有需要单独嵌入或签名的库。

设置了 `shareTarget` 时，分享扩展也要签名，用的是同一团队下、针对扩展自身 ID 的描述文件（应用是 `com.example.notes`，扩展就是 `com.example.notes.share`）：优先用 `ios.shareProfile`，否则从已安装的描述文件中挑选最匹配的。通配符描述文件（`com.example.*`）可以同时覆盖两者。你需要在 developer.apple.com 上注册扩展的 ID，并像为应用生成描述文件那样，为它也生成一个。

如果 `shareTarget` 要接收文件，还需要一个 App Group `group.<app ID>`，扩展通过它把文件交给应用。在 developer.apple.com 上注册这个 group，为两个 ID（应用的和扩展的）开启 App Groups 能力并选中它，然后重新生成两者的描述文件。通配符 ID 不能使用 App Groups。如果某个描述文件缺少这个 group，构建会停下来并告诉你。iOS 模拟器不需要这些设置。另外，自带分享面板（`platform/sharesheet`）的应用无论接收什么内容，也都需要这个 group 来存放数据。

`asuka publish --target ios` 会构建并上传到 App Store Connect（见[发布到应用商店](#发布到应用商店)）；也可以用 Apple 的 Transporter 上传。

**隐私清单。** App Store 要求每个应用都提供隐私清单，为它用到的、Apple 列出的需声明理由的每个 API 说明理由。Asuka 会根据二进制实际用到的 API 自动生成这份清单：Asuka 会读取时钟和文件时间。清单声明应用不做追踪；应用收集的数据则按 `ios.collected` 列出的写入，App Store Connect 会拿它和应用的隐私标签对照：

```toml
[[ios.collected]]
type = "EmailAddress"
linked = true
purposes = ["AppFunctionality"]
```

`type` 和 `purposes` 使用 Apple 的名称并去掉前缀（`NSPrivacyCollectedDataType`、`NSPrivacyCollectedDataTypePurpose`）；`linked` 表示数据与用户身份关联，`tracking` 表示数据用于追踪用户（见 [asuka.toml 参考](asuka-toml.md#ios)）。如果你的应用会进行追踪，或者清单需要的内容不止这些，就自己写一份 `ios/PrivacyInfo.xcprivacy`，同时把上面那些理由也写进去。Asuka 会改用你的版本，`ios.collected` 也随之被忽略。SQLite 是应用可执行文件的一部分：Asuka 写入的理由已经涵盖了它用到的 API（文件时间、磁盘剩余空间），你自己写的清单也要包含这些理由。

## Android

发布版要用你的上传密钥签名。先生成一个（只需一次），并妥善保管：

```sh
keytool -genkeypair -v -keystore upload.jks -alias upload -keyalg RSA -keysize 2048 -validity 10000
```

在 `asuka.toml` 里指定它（`android.keystore`、`android.keyAlias`），并通过环境变量提供密码：

```sh
ASUKA_KEYSTORE_PASSWORD=... asuka build --target android
```

（如果密钥的密码与 keystore 的不同，还要设置 `ASUKA_KEY_PASSWORD`；在 CI 中，可以用 `ASUKA_KEYSTORE` 和 `ASUKA_KEY_ALIAS` 指定 keystore 和别名。）这会生成一个用于 Google Play 的 `.aab`，支持 64 位和 32 位 ARM 手机以及 x86_64（Android 模拟器、Chromebook），要求 Android 7 及以上。其中是为每个架构编译好的应用。Play 会根据它为每台手机生成只包含该机架构的 APK。使用了 `platform/sqlite` 的应用，每个架构下的应用里都编译进了 SQLite。`asuka publish --target android` 会构建并上传到 Google Play（见[发布到应用商店](#发布到应用商店)）。

加上 `--apk` 则会生成一个已签名、包含所有架构的发布版 `.apk`，可以直接安装（`adb install dist/<Name>.apk`）：适合测试发布构建，或者不经应用商店分发应用。再配合 `--abi`（以逗号分隔指定 `arm64-v8a`、`armeabi-v7a`、`x86_64`，例如 `--abi arm64-v8a`），可以只编译并打包指定的 ABI，加快本地安装或直接构建单架构 APK。

**电视**：在 `asuka.toml` 的 `[tv]` 中设置 `android = true` 后，Android 构建同时也是 Android TV 应用，手机和电视共用同一个 `.aab`。`asuka build --target tvos` 会生成 Apple TV 应用：一个用 tvOS 描述文件签名的 `.ipa`，位于 `dist/tvos`；`asuka publish --target tvos` 则负责上传它（见[发布到应用商店](#发布到应用商店)）。见[电视](tv.md)。

**Apple Watch**：`asuka build --target watchos` 会生成一个独立手表应用：位于 `dist/watchos` 的 `.ipa`，用 watchOS 描述文件签名（携带它的小 iPhone 应用则用 iOS 描述文件签名），`asuka publish --target watchos` 会把它上传（见[发布到应用商店](#发布到应用商店)）。如果在 `asuka.toml` 的 `[watch]` 中写了 `companion = true`，手表应用就改由 iPhone 应用携带：`asuka build --target ios` 会把两者构建进同一个 `.ipa`。见 [Apple Watch 与 Wear OS](watch.md)。

**Wear OS**：`asuka build --target wearos` 会生成一个独立的 Wear OS 应用：位于 `dist/wearos` 的 `.aab`，和 Android 一样用上传密钥签名（加 `--apk` 则生成 `.apk`），支持 Wear OS 3 及以上；`asuka publish --target wearos` 会把它上传到 Google Play 的 Wear OS 轨道，放在同一应用 ID 的商品详情里（见 [Wear OS](watch.md#wear-os)）。

## 发布到应用商店

`asuka publish` 会像 `asuka build` 一样制作发布构建，然后通过商店的 API 上传。动手之前，它会先向商店确认那些可能导致失败的条件：应用是否存在、密钥是否有权上传、该版本是否还接受新构建、TestFlight 群组是否存在。这样就不会白白构建一个注定传不上去的包。每个构建的编号都是商店中现有最大编号加一（且不小于 `asuka.toml` 中的 `build`），所以两次发布之间不需要手动递增。如果想指定编号，可以用 `--build 42`。

**App Store Connect。** 在 App Store Connect 中（Users and Access › Integrations › App Store Connect API）创建一个具有 App Manager 角色的 API 密钥，下载它的 `.p8` 文件，然后在 `asuka.toml` 或环境变量中指定（`ASUKA_ASC_KEY_ID`、`ASUKA_ASC_ISSUER_ID`，以及 `ASUKA_ASC_KEY`，值为 `.p8` 的路径或文件内容）。没有指定 `key` 时，会像 `altool` 那样到 `~/.appstoreconnect/private_keys` 中查找 `AuthKey_<id>.p8`。不要把 `.p8` 提交到仓库里。另外，要先在 App Store Connect 中添加这个应用（Apps › + › New App），并填上它的 bundle ID。

```toml
[ios.appStoreConnect]
keyId = "ABC123DEF4"
issuerId = "57246542-96fe-1a63-e053-0824d011072a"
```

```sh
asuka publish --target ios                                    # 上传到 TestFlight：分发给团队内部测试员
asuka publish --target ios --groups "Friends, QA" --notes "Try the new sync."
asuka publish --target ios --review --notes @release-notes/ios --release manual
```

它会上传 `.ipa`，等待 Apple 处理完成（通常要几分钟，有时要一个小时甚至更久），并打印 Apple 给出的警告或拒绝原因，然后：

- `--notes` 是 TestFlight 的“测试内容”（What to Test），加上 `--review` 时也是 App Store 的“新功能”（What's New）。可以直接写文本，也可以用 `@file` 指定一个文件（使用应用的主要语言），或者用 `@dir` 指定一个目录，每种语言一个文件，文件名使用 App Store Connect 的语言代码（`en-US.txt`、`ja.txt`）。更新版本时，该版本支持的每种语言都需要提供“新功能”说明。
- `--groups` 按名称把构建分发给 TestFlight 群组。如果是外部群组（团队以外的测试员），构建会先进入 Beta 版审核，所以请先在 TestFlight 中填好测试信息。
- `--review` 会在 App Store 版本（即 `asuka.toml` 中的 `version`）不存在时创建它，为它关联这个构建，然后提交审核。首次提交之前，需要先在 App Store Connect 中填好商品页信息、截图和隐私问卷，缺了什么会打印出来。`--release auto` 在审核通过后自动发布，`--release manual` 则等你手动发布。
- `--no-wait` 在 Apple 收到上传后就结束，不再等待处理。

`asuka publish --target mac --appstore` 用同一个密钥为 Mac App Store 做同样的事：上传 `.pkg`（由 `--appstore` 构建），使用应用的 macOS 构建和版本、Mac 版 TestFlight，以及审核。

`asuka publish --target tvos` 则为 Apple TV 应用做这件事，密钥和选项都相同：上传 tvOS 的 `.ipa`（用该应用 ID 的 tvOS App Store 描述文件签名，可以用 `--profile` 指定；iPhone 应用的描述文件不能给它签名），使用应用的 tvOS 构建和版本、TestFlight 群组，以及审核。在 App Store Connect 中，iPhone 应用和 Apple TV 应用是同一条记录，共用一个 bundle ID 和其中的 App 内购买项目：请先给这条记录加上 tvOS（在应用页面选择 Add Platform › tvOS），`asuka publish` 会在构建之前检查这一点。

**Google Play。** 在 Google Cloud 中创建一个服务账号，并为它生成 JSON 密钥（IAM › Service accounts › Keys）；所在项目需要开启 Google Play Android Developer API。然后在 Play Console 的 Users and permissions 中邀请这个服务账号的邮箱，并授予它发布该应用的权限。在 `asuka.toml`（`[android]` 中的 `serviceAccount = "play.json"`）或 `ASUKA_PLAY_SERVICE_ACCOUNT`（文件路径或 JSON 内容）中指定这个密钥。注意，应用的第一个 `.aab` 只能在 Play Console 中上传：先在那里创建应用并手动上传第一个构建，之后的构建再交给 `asuka publish`。

```sh
asuka publish --target android                                # 内部测试轨道
asuka publish --target android --track beta --notes @release-notes/android
asuka publish --target android --track production --rollout 0.1
```

- `--track` 可以是 `internal`（默认）、`alpha`（封闭测试）、`beta`（开放测试）、`production`，或者某个封闭测试轨道的名称。
- `--rollout 0.1` 把这次发布推送给十分之一的用户，之后可以在 Play Console 中逐步扩大比例。`--draft` 只创建草稿，之后到 Play Console 里发布。应用正式上架之前，Play 只接受草稿，所以这时的发布都会变成草稿。
- `--notes` 是版本说明（最多 500 个字符）：直接写的文本或 `@file` 使用商品详情的默认语言；`@dir` 则每种语言一个文件，文件名使用 Play 的语言代码（`en-US.txt`、`ja-JP.txt`）。
- 如果应用有正在审核中的更改，命令会停下来；加上 `--cancel-review` 可以取消那次审核，把那些更改随这次发布一起提交。如果 Play 暂存着应用的更改等你提交（比如被拒之后），这些更改会被保存下来，由你在 Play Console 中提交。

`--file dist/Notes.ipa`（或 `.aab`）会上传一个之前用 `asuka build` 构建好的包，而不是重新构建。

## macOS

```sh
asuka build --target mac
```

这条命令在 Mac 上生成 `dist/darwin-arm64/<Name>.app`：一个面向 Apple 芯片 Mac 的应用，要求 macOS 11 及以上；旁边还有 `<name>-<version>-darwin-arm64.zip`，即用于分发的应用（按 Apple 工具的方式压缩，保留签名和公证）。加上 `--arch amd64` 则在 `dist/darwin-amd64` 中生成面向 Intel Mac 的版本，这是单独的一次构建（不会合成一个同时支持两者、体积翻倍的通用应用）。每次构建的文件名都各不相同，因此可以并排放进同一个 Release。应用里有它的可执行文件、应用的设置（`Contents/Resources/asuka-app.json`）、Info.plist、图标、语言和资源，采用临时签名（ad hoc），可以在你自己的 Mac 上运行。和 iOS 一样，应用导入的包会从 `ios.usage` 中带上它们的用途说明（定位的用途说明在 Mac 上是 `NSLocationUsageDescription`，取自 `NSLocationWhenInUseUsageDescription`），以及强化运行时（hardened runtime）所需的对应 entitlement（`com.apple.security.device.camera`、`...audio-input`、`...personal-information.location` 等）。缺少这些 entitlement，用 Developer ID 签名的应用就无法访问相机、麦克风或用户数据。应用的平台包的 Swift 会针对这次构建的架构编译进可执行文件（见[平台包](native.md)）。使用了 `platform/sqlite` 的应用，SQLite 也会编译进可执行文件（见[库文件](data.md#库文件)）。

`.zip` 旁边还有 `<name>-<version>-darwin-arm64.dmg`，即应用的磁盘映像，这也是 Mac 应用最常见的下载形式：打开后是一个窗口，应用和“应用程序”文件夹并排摆着，把前者拖到后者上即可安装；映像的图标就是应用的图标。它经过压缩（LZFSE），和应用用同一个身份签名；加上 `--notarize` 时，它也会被公证并装订票据。直接在磁盘映像里运行的应用无法自我更新（`update.unsupported()` 返回 `.translocated`），拖到“应用程序”文件夹之后就可以了。`--package dmg` 只生成磁盘映像，`--package zip` 只生成 `.zip`；`asuka.toml` 的 `mac.packages` 对每次构建都起同样的作用：

```toml
[mac]
packages = ["dmg"]   # 默认是 "zip" 和 "dmg"
```

要在 Mac App Store 之外分发给别人，需要用你的 Developer ID 签名，再交给 Apple 公证，这样 Gatekeeper 才会放行：

```sh
xcrun notarytool store-credentials asuka   # 只需一次：填入你的 Apple ID、团队和 App 专用密码
asuka build --target mac --sign "Developer ID Application: Your Name (TEAMID)" --notarize asuka
```

`--notarize` 会把签好名的应用发给 Apple 的公证服务并等待结果（通常几分钟）。如果被拒，它会打印公证服务返回的日志；通过后，它会把公证票据装订（staple）到应用上，这样离线时也能打开；接着对用同一身份签名的磁盘映像做同样的处理。在 CI 中，`--notarize env` 会从环境变量中读取 `ASUKA_APPLE_ID`、`ASUKA_APPLE_PASSWORD`（App 专用密码）和 `ASUKA_TEAM_ID`，而不是使用钥匙串中保存的配置。

推送（`platform/push`）、通过 Apple 登录（`platform/appleauth`）、App Attest（`platform/integrity`）和 iCloud（`platform/icloud`）所需的 entitlement 只有描述文件才能授予。在 developer.apple.com 的 Profiles 中，为应用的 ID 创建一个 macOS Developer ID 描述文件（该 ID 需要开启上述能力），然后下载下来：

```sh
asuka build --target mac --profile Notes.provisionprofile --notarize asuka
```

描述文件会以 `Contents/embedded.provisionprofile` 的形式放进应用。签名时，应用会从描述文件授予的 entitlement 中取出它的包需要的那些（`com.apple.developer.aps-environment`、`com.apple.developer.applesignin`、`com.apple.developer.devicecheck.appattest-environment`），再加上应用 ID、团队和强化运行时。描述文件缺了什么，构建会告诉你。不加 `--sign` 时，签名身份取钥匙串中该描述文件允许的证书（Developer ID Application）；如果 `--sign` 指定的身份不在描述文件中，会报错。`--profile` 可以是文件路径，也可以是已安装描述文件的名称或 UUID；`ASUKA_MAC_PROFILE` 和 `asuka.toml` 的 `mac.profile` 作用相同。三者都没有指定时，使用了这些包的应用会用已安装的（位于 Xcode 描述文件目录中的）与其 ID 最匹配的描述文件签名；一个都找不到，就不带描述文件签名，此时构建会告诉你哪些功能在 Mac 上无法使用，应用的其余部分照常工作。

`--appstore` 则改为生成用于 Mac App Store 的 `dist/darwin-arm64/<name>-<version>-darwin-arm64.pkg`：应用运行在 App 沙盒中（允许访问网络和用户选择的文件），用 Mac App Store 描述文件对应的证书签名（Apple Distribution；描述文件依次取 `asuka.toml` 的 `mac.appStoreProfile`、`--profile`、最佳匹配），安装包则用团队的 Mac Installer Distribution 证书签名。`asuka publish --target mac --appstore` 会构建它，并像 iOS 应用一样上传到 App Store Connect：支持 TestFlight 的 `--groups`、提交 Mac App Store 审核的 `--review`、`--notes`，以及用 `--file` 上传之前构建好的 `.pkg`（见[发布到应用商店](#发布到应用商店)）。如果应用的某个包需要更高版本的 macOS（比如 `platform/camera` 需要 macOS 13），应用会在 Info.plist 里写明。公证只适用于在商店之外分发的应用，所以同时使用 `--notarize` 和 `--appstore` 会报错。

## Windows

```sh
asuka build --target windows                 # x64，Windows on Arm 上以模拟方式运行
asuka build --target windows --arch arm64    # 在 Arm PC 上原生运行
```

这会生成一个文件夹 `dist/windows-amd64/<Name>`（Arm 版为 `windows-arm64`）：`<Name>.exe` 就是应用本身，在 Windows 上由 clang、在任意系统上由 Zig 为对应架构构建；旁边的 `asuka-app.json` 是应用的设置；然后是应用的资源。使用了 `platform/sqlite` 的应用，SQLite 编译在 `.exe` 里。`.exe` 是一个 GUI 程序（不会弹出控制台窗口），链接进了各种资源：Windows 所需各尺寸的图标、版本信息（来自 `version` 和 `build`），以及一份面向 Windows 10 和 11 的清单（manifest），声明使用通用控件 6、支持每显示器 DPI 感知和 UTF-8，并让程序以打开它的用户身份运行（无论程序叫什么名字，都不会要求管理员权限）。如果应用目录里有自己的资源目标文件（COFF 格式的 `.syso`，如 `rsrc_windows_amd64.syso`），就改用其中的资源。

文件夹旁边是用于分发的安装包，种类和 electron-builder 生成的一样。它们都由 `asuka build` 构建，在任意系统上都可以，不需要 NSIS、WiX 或 Windows SDK：

- `<name>-<version>-windows-amd64-setup.exe`：安装程序。和如今大多数 Windows 应用一样，一键即可安装：它为运行它的用户安装应用，不需要管理员权限，也不提任何问题，装到 `%LOCALAPPDATA%\Programs\<Name>`（应用在这里可以[自我更新](#自动更新)），在“开始”菜单里放一个快捷方式，并在“设置”的“已安装的应用”里列出应用及其版本、发布者、大小和卸载程序，装好后打开应用。再次运行（新版本的安装程序）会就地更新应用：如果应用正开着，会先征得同意再关闭它；旧版本有而新版本没有的文件会被删掉。卸载程序是应用文件夹里的 `Uninstall <Name>.exe`，它会移除应用、快捷方式以及应用注册过的内容（URL scheme、文件类型、通知）；应用保存的数据会保留。为了方便脚本和 IT 部门使用，两者都支持用 `/S` 静默安装或卸载（这时安装程序不会打开应用），安装程序还可以用 `/D=<folder>` 指定别的安装文件夹，用法和 NSIS 的安装程序相同。两者都使用用户的 Windows 显示语言，只要是 Asuka 已翻译的语言都可以（否则用英语；阿拉伯语和希伯来语从右到左显示），并用目录文件里 `asuka.appName` 的译名来称呼应用：取应用的语言中用户最能读懂的那一种（见[系统显示的内容](i18n.md#系统显示的内容)）。用 `/LANG=de` 可以指定另一种语言。“开始”菜单和“已安装的应用”里显示的是应用的 `name`，和应用自己创建的快捷方式一致。
- `<name>-<version>-windows-amd64.zip`：压缩好的文件夹，解压到哪里都能用。它是便携版，放在用户有写权限的位置时同样能自我更新。
- `<name>-<version>-windows-amd64.msi`：加上 `--package msi` 时生成。这是一个 Windows Installer 包，供 IT 部门用 Intune、Configuration Manager 或组策略部署，或者直接运行 `msiexec`。它以管理员权限为这台电脑的所有用户安装应用，装到 `Program Files\<Name>`（用 `INSTALLDIR=` 指定别的文件夹，之后的版本也会装到那里），在“开始”菜单里放一个快捷方式（设置了 `windows.desktopShortcut` 时桌面上也放一个），并在“已安装的应用”中列出它的图标、版本、发布者和 `windows.homepage`。它还为这台电脑的所有用户注册应用的 URL scheme、文件类型和通知，应用自己就不再注册这些。

  ```sh
  msiexec /i notes-1.2.0-windows-amd64.msi /qn   # 静默安装，需要管理员
  msiexec /x notes-1.2.0-windows-amd64.msi /qn   # 全部卸载
  ```

  不加 `/qn` 时，它会请求管理员权限，只显示 Windows Installer 的进度，不提任何问题。新版本的 MSI 会替换已安装的版本（和 WiX 一样的重大升级），“已安装的应用”里只留下一项；旧版本的 MSI 不能装在新版本上。每个版本的 MSI 都有同一个升级代码，它是由应用的 `id` 生成的 GUID（所以各个版本要保持 `id` 不变；以前用别的工具做过 MSI 的话，用 `windows.upgradeCode` 沿用那时的升级代码）；版本号必须是 Windows Installer 能比较的，最大 255.255.65535。MSI 装好的应用不会自我更新（`update.unsupported()` 返回 `.managed`）：它的文件归 Windows Installer 管，绕过它替换文件，下次修复时又会被改回去。像分发第一个版本那样分发每个版本的 MSI，装上第一个版本的那套部署也会装上下一个。
- `<name>-<version>-windows-amd64.msix`：加上 `--package msix` 时生成。它把应用打成一个包，用于上架 [Microsoft Store](https://partner.microsoft.com/dashboard) 或旁加载（`Add-AppxPackage`、应用安装程序、Intune）。它的清单把应用声明为完全信任（full trust）的桌面应用，并声明磁贴图像、URL scheme、文件类型和通知的激活器（打包的应用无法在运行时注册这些），还会声明目录文件里的语言（源语言排在最前；没有目录文件时为英语），Microsoft Store 会据此列出应用支持的语言。这些图像都由 `icon` 生成：Windows 绘制它们时用到的每一种缩放比例（100% 到 400%）各有一份，任务栏、“开始”菜单、标题栏和文件资源管理器需要的各个尺寸也各有一份，而且图标背后不加底板，所以任务栏显示的就是图标本身，在任何显示器上都很清晰。有目录文件时，应用在各个语言中的名称和描述分别取自该语言的 `asuka.appName` 和 `asuka.appDescription`（某个语言没有写时用源语言的，源语言也没有时用 `name` 和 `linux.summary`）：“开始”菜单、任务栏、“已安装的应用”和 Microsoft Store 会用用户的 Windows 语言显示它们；如果应用不支持用户的语言，就显示源语言的版本。这些文字和图像都放在包里的 `resources.pri` 中，构建会像 Windows SDK 的 `makepri` 那样生成它。Microsoft Store 接受未签名的包，由它负责签名：把 `windows.identityName` 和 `windows.publisherId` 设为合作伙伴中心“产品标识”页面给出的值，再上传即可。如果要旁加载，就像 `.exe` 一样给它签名（见下文），所用证书的使用者必须是 `windows.publisherId`（默认是 `CN=` 加上 `windows.publisher`），并且受这台 PC 信任。MSIX 由 Windows 负责安装、更新和卸载，应用不会自我更新（`update.unsupported()` 返回 `.managed`）。

`--package installer,msix` 可以从 `zip`、`installer`、`msi` 和 `msix` 中挑选要生成的几种；在 `asuka.toml` 的 `windows.packages` 里写同样的内容，则对每次构建都生效。默认生成安装程序和 `.zip`：

```toml
[windows]
packages = ["installer", "zip", "msi", "msix"]
publisher = "Example Inc."
homepage = "https://example.com"
```

为了让 SmartScreen 知道应用出自谁手，要用导出为 `.pfx` 的代码签名证书给它签名。构建会为 `.exe`、安装程序及其卸载程序、MSI 以及 MSIX 签名。

```sh
ASUKA_WINDOWS_CERT=cert.pfx ASUKA_WINDOWS_CERT_PASSWORD=... asuka build --target windows
```

构建会用 SHA-256 签名，并为签名加盖时间戳，这样证书过期后签名依然有效。时间戳取自第一个响应的 RFC 3161 服务器：先尝试 `ASUKA_WINDOWS_TIMESTAMP` 中列出的服务器（逗号分隔），没有设置的话依次尝试 DigiCert、Sectigo 和 GlobalSign。如果都没有响应，构建会失败并说明原因；设置 `ASUKA_WINDOWS_TIMESTAMP=none` 则不加时间戳（这样签名会随证书一起失效）。在 Windows 上用 `signtool` 签名（来自 Windows SDK；优先用 `PATH` 中的，否则用已安装的最新版本），在其他系统上用 `osslsigncode`（`brew install osslsigncode`、`apt install osslsigncode`）。不设置 `ASUKA_WINDOWS_CERT` 时，`.exe` 不会被签名。如果证书存放在硬件令牌或云服务（Azure Trusted Signing、密钥保管库）中，就要用它们自己的工具签名：把 `ASUKA_WINDOWS_SIGN_COMMAND` 设为那个工具的命令，在命令中放文件路径的位置写 `%1`，构建就会改为对每个要签名的文件运行这条命令：

```sh
ASUKA_WINDOWS_SIGN_COMMAND='AzureSignTool sign -kvu https://vault.vault.azure.net -kvc cert -kvm -tr http://timestamp.digicert.com -td sha256 %1' \
  asuka build --target windows
```

会显示通知的应用（`platform/notify`）第一次运行时，会在用户的“开始”菜单里创建一个快捷方式，因为 Windows 要求应用有快捷方式才能发送 toast 通知。快捷方式的 AppUserModelID 取 `asuka.toml` 的 `id`（没有的话就根据应用名称生成一个）。

## Linux

```sh
asuka build --target linux                  # 当前机器的架构，否则为 amd64
asuka build --target linux --arch arm64     # amd64 或 arm64
```

Linux 构建可以在任何系统上完成，构建时不需要安装 GTK（应用启动时才打开 GTK 4 和 libadwaita）：在 Linux 上用本机的 C 编译器构建，在其他系统上用 Zig 构建。它会在 `dist/linux-amd64`（`--arch arm64` 时为 `linux-arm64`）中生成：

- `<name>/`：一个按安装前缀（install prefix）结构组织的文件夹，以应用名的小写形式命名（`My Notes` 会变成 `my-notes`），其中包括：
  - `bin/my-notes`：应用本身，一个可执行文件；
  - `share/my-notes/assets` 和 `share/my-notes/asuka-app.json`：应用的资源和设置，同样以 `bin/` 为起点找到；
  - `share/applications/<id>.desktop`：启动器显示和运行的入口；
  - `share/icons/hicolor/<size>/apps/<id>.png`：`icon` 从 16 到 512 像素的各个尺寸；
  - `share/metainfo/<id>.metainfo.xml`：AppStream metainfo，软件中心展示的就是它。

  可以直接在这个文件夹里运行 `bin/my-notes`，也可以把它安装到某个前缀下，让启动器能找到它：

  ```sh
  tar -xzf my-notes-1.0-linux-amd64.tar.gz --strip-components=1 -C ~/.local
  ```

- `my-notes-<version>-linux-<arch>.tar.gz`：上面那个文件夹的压缩包，用于分发。
- `my-notes-<version>-linux-<arch>.deb`（用于 Debian 和 Ubuntu）和 `my-notes-<version>-linux-<arch>.rpm`（用于 Fedora）：把上面那个文件夹像系统自带的应用一样装到 `/usr` 下。包管理器会一并装上应用需要的发行版组件：GTK 4.14、libadwaita 1.5、libsoup、可执行文件构建时所针对的 glibc，以及应用的包要打开的库（`WebView` 用的 WebKitGTK、`platform/pdf` 用的 Poppler、音视频用的 GStreamer 等）。desktop 文件、图标和 MIME 类型的桌面缓存由系统自己的触发器（trigger）刷新。预发布版本排在正式版本之前（`1.3.0-beta.1` 会写成 `1.3.0~beta.1`）。有了你的 OpenPGP 密钥（见[下文](#签名的软件包与软件源)），`.rpm` 会像 `rpm --addsign` 那样签名：

  ```sh
  sudo apt install ./my-notes-1.0-linux-amd64.deb
  sudo dnf install ./my-notes-1.0-linux-amd64.rpm
  ```

- `my-notes-<version>-linux-<arch>.AppImage`：单个文件形式的应用，下载后直接运行即可，要求发行版自带 GTK 4.14 和 libadwaita 1.5（AppImage 里不包含它们）；desktop 文件和图标放在 AppImage 工具和启动器能找到的位置。在没有 FUSE 的环境（比如容器）里，可以加上 `--appimage-extract-and-run` 运行。配置了[自动更新](#自动更新)时，它会像 `.tar.gz` 的前缀一样自我更新，并且带有 AppImageUpdate、appimageupdatetool 和 AppImageLauncher 读取的更新信息（`--appimage-updateinformation` 会打印出来）：指向最新 GitHub release 里的 `.zsync`，或者 `url` 下的那个，由 `asuka build` 写在更新包旁边。有你的 OpenPGP 密钥时，它会像 `appimagetool --sign` 那样签名：签名和公钥放在运行时的几个段里，AppImageUpdate 和 appimageupdatetool 会校验：一旦签过名，用别的密钥签名或者没有签名的更新都会被拒绝。它用 [AppImage 运行时](https://github.com/AppImage/type2-runtime)制作，运行时只下载一次，放进构建缓存并校验；要离线构建，把 `ASUKA_APPIMAGE_RUNTIME` 设为你自己的 `runtime-x86_64` 或 `runtime-aarch64` 即可。
- `my-notes-<version>-linux-<arch>.flatpak`：一个 [Flatpak](https://flatpak.org) 包，以及构建它所用的清单 `<id>.yml`。它基于 GNOME 运行时（`linux.flatpakRuntime`，默认 50）打包上面那个文件夹的 `bin` 和 `share`，带上 GTK 应用需要的权限（Wayland 和作为后备的 X11、GPU、网络）、应用所用的包要求的权限（`platform/audio` 要声音服务器，`platform/bluetooth` 要 BlueZ），以及这些包在 GNOME SDK 里编译的库（`platform/pdf` 的 Poppler）。装了 `flatpak-builder` 的机器上（Linux，且是本机的架构），`asuka build` 会用它构建这个包，第一次会为你从 Flathub 安装运行时和 SDK；在别的机器上只写出清单，并说明原因（`sudo apt install flatpak-builder`、`sudo dnf install flatpak-builder`）。用户这样安装，运行时从 Flathub 下载：

  ```sh
  flatpak install --user my-notes-1.0-linux-amd64.flatpak
  flatpak run com.example.notes
  ```

  Flathub 用它自己仓库里的清单构建应用：提交这份清单，把来源换成 release 里的 `.tar.gz`（`type: archive`，写上 `url` 和 `sha256`）。Flathub 要求 ID 至少有三段（`com.example.notes`），metainfo 里要有简介、描述、许可证、开发者和至少一张截图（`linux.screenshots`），图标至少 256 像素：这些构建都会按 `asuka.toml` 写好。

运行应用的机器需要 GTK 4.14 和 libadwaita 1.5 或更高版本（GNOME 运行时 46 及以上都满足）。应用的 ID 就是它的 application ID：desktop 文件、图标、D-Bus 名称（再次启动时会显示第一个实例的窗口）以及数据目录（`~/.local/share/<id>`）都以它命名。ID 只能包含字母、数字、`_` 和 `-`，至少要有两段，并且每一段都不能以数字开头。

`--package deb,appimage` 只生成其中几种，可选 `tar.gz`、`deb`、`rpm`、`appimage` 和 `flatpak`（清单和包）；`asuka.toml` 的 `linux.packages` 对每次构建都起同样的作用。配置了[自动更新](#自动更新)的构建无论如何都会写出更新包，也就是那个 `.tar.gz`。除了 Flatpak 包，这些格式都由 `asuka build` 自己写出，在任何系统上都可以，不需要 `dpkg`、`rpmbuild` 或 `mksquashfs`。

通过 `.deb`、`.rpm` 或 Flatpak 安装的应用由它们负责更新，应用不会自我更新（`update.unsupported()` 返回 `.managed`）；能自我更新的是解压到用户自己前缀下的 `.tar.gz`，以及放在用户可写文件夹里的 AppImage。

desktop 文件、metainfo 和软件包的内容在 `asuka.toml` 中设置：

```toml
[linux]
summary = "Write things down"
description = """
Notes, kept on your computer.

A second paragraph."""
categories = ["Office"]
keywords = ["memo"]
license = "MIT"
developer = "Example Inc."
homepage = "https://example.com"
screenshots = ["https://example.com/notes.png"]
flatpakRuntime = "50"
packages = ["tar.gz", "deb", "rpm", "appimage", "flatpak"]   # 默认全部生成
maintainer = "Example Inc. <dev@example.com>"
debDepends = ["libfoo1 (>= 1.2)"]
rpmRequires = ["foo >= 1.2"]
```

`categories` 取自 [freedesktop.org 的分类表](https://specifications.freedesktop.org/menu-spec/latest/category-registry.html)（默认 `Utility`；`.deb` 的 section 也据此确定）；`license` 是一个 SPDX 表达式。Flathub 和软件中心都要求提供简介（summary）、描述、许可证和开发者。`maintainer` 是 `.deb` 和 `.rpm` 中写明的维护者（默认取 `developer`）；`debDepends` 和 `rpmRequires` 是它们额外依赖的软件包，按各自的语法书写（`.deb` 里 `a | b` 表示二者任一，`.rpm` 里写作 `(a or b)`）。

### 签名的软件包与软件源

用户只要添加一次你的 apt 或 dnf 软件源，之后每个新版本都会随系统更新（`apt upgrade`、`dnf upgrade`、软件中心）一起到达，并用你的密钥校验。先生成一次用来签名的 OpenPGP 密钥（RSA 4096）：

```sh
asuka linux keygen --uid "Example Inc. <dev@example.com>"
```

它把私钥 `asuka-linux.key` 和公钥 `asuka-linux.asc` 写到配置目录下的 `asuka/linux-keys`（用 `--out` 换一个位置）。和更新密钥一样，私钥不要放进代码仓库：存进密码管理器和 CI 的 secrets 里。用户的系统只信任这一把密钥，所以软件源永远不会改用另一把签名。在 CI 中用 `ASUKA_LINUX_GPG_KEY` 提供密钥（或它的文件路径），密钥有口令时用 `ASUKA_LINUX_GPG_PASSPHRASE` 提供（生成密钥时设置了它，就会用它加密密钥）；在你自己的电脑上则用 `linux.signingKey` 指向它的路径：

```toml
[linux]
signingKey = "~/.config/asuka/linux-keys/asuka-linux.key"

[linux.repository]
url = "https://packages.example.com/notes"   # 软件源对外提供的地址
s3 = { bucket = "packages", prefix = "notes", endpoint = "https://<account>.r2.cloudflarestorage.com" }
```

有了密钥，`asuka build` 会给 `.rpm` 和 AppImage 签名。接着 `asuka publish --target linux` 把 `.deb` 和 `.rpm` 写进 `linux.repository` 指定的软件源（它的 `s3` 存储桶，或者用 `dir` 指定的目录），也可以用 `--repo` 指定（一个目录，或 `s3://bucket/prefix`）。写入的内容都会签名，软件源里已有的版本会保留；如果配置了 `updates`，更新包照常发布到 `updates` 指定的位置：

```sh
asuka publish --target linux --repo ../packages
asuka publish --target linux --arch arm64 --repo s3://packages/notes
```

软件源里的内容全部由 `asuka publish` 自己用 Go 写出：

- `key.asc` 和 `key.gpg`：公钥，分别是 ASCII 封装和二进制格式；
- `deb/`：apt 软件源，包括 `dists/stable/InRelease`（以及 `Release`、`Release.gpg`）、每个架构的 `Packages`（也按摘要另存一份，即 `by-hash`，apt 从那里获取，所以它读到的索引一定和它读到的 `InRelease` 是同一个版本），软件包放在 `pool/` 下；
- `rpm/stable/`：dnf 软件源，包括签过名的 `repodata/repomd.xml`（签名在 `repomd.xml.asc`）和它引用的文件，软件包放在 `Packages/` 下；另有 `rpm/notes.repo`，是这个软件源的 dnf 配置。

预发布版本会进入它所属渠道的 suite 和软件源（`beta`，以及 `rpm/notes-beta.repo`），测试版用户把它和 `stable` 一起添加即可。每次发布都在其他发布写入的内容上追加，各个架构也可以同时发布（比如每个架构一个 CI 任务）：只有当 `InRelease` 和 `repomd.xml` 仍是这次发布读到的那一份时才会写入（S3、R2、MinIO 和 RustFS 的条件写入，即 `If-Match` 和 `If-None-Match`；目录则用锁文件），否则重新读取后再追加。如果某个服务忽略这两个请求头，同一时刻发布的两个版本可能会丢掉一个：在这类服务上请逐个发布。放在 S3 存储桶里时，索引文件以不缓存的方式提供（R2、MinIO、RustFS 等兼容服务用 `s3.endpoint` 或 `AWS_ENDPOINT_URL` 指定地址）；所用凭据需要 `s3:GetObject`、`s3:PutObject`、`s3:DeleteObject` 和 `s3:ListBucket` 权限（没有 `s3:ListBucket` 时，S3 对尚不存在的文件会返回 403，发布会就此停下；MinIO 和 RustFS 则返回 404，发布会继续，只是无法列出的旧索引会保留下来）。用 Web 服务器或 CDN 通过 HTTPS 提供这个目录。

用户只需执行一次以下命令（`asuka publish` 会用你的 `url` 打印出来）。在 Debian 和 Ubuntu 上：

```sh
curl -fsSL https://packages.example.com/notes/key.asc | sudo gpg --dearmor -o /etc/apt/keyrings/notes.gpg
echo "deb [signed-by=/etc/apt/keyrings/notes.gpg] https://packages.example.com/notes/deb stable main" | sudo tee /etc/apt/sources.list.d/notes.list
sudo apt update && sudo apt install notes
```

在 Fedora 上（`gpgcheck` 和 `repo_gpgcheck` 都已开启：dnf 会校验软件包和软件源的元数据，第一次会询问是否信任这把密钥）：

```sh
sudo dnf config-manager addrepo --from-repofile=https://packages.example.com/notes/rpm/notes.repo
sudo dnf install notes
```

（Fedora 41 之前用 `sudo dnf config-manager --add-repo …`。）`rpm -K` 会用 rpm 信任的密钥校验下载下来的 `.rpm`（先 `sudo rpm --import https://packages.example.com/notes/key.asc`）。

## Web

```sh
asuka build --target web
```

这会在 `dist/web` 中生成一个静态网站，包括：`index.html`、WebAssembly 形式的应用（由 Zig 构建）、Asuka 的脚本、应用的 service worker、应用的资源、带图标的 Web 应用清单（manifest）、gzip 压缩副本，以及供 Cloudflare 和 Netlify 使用的 `_headers` 文件。文件名中带有内容摘要，所以除了 `index.html`、清单和 `sw.js` 之外，其他文件都可以永久缓存；service worker 会保存这些文件，让应用离线也能启动（见[离线](web.md#离线)）。你可以用任何 Web 服务器或 CDN 托管这个文件夹，但 `.wasm` 必须以 `application/wasm` 类型提供，并且要通过 HTTPS 访问（service worker、Web Push 和安全存储都依赖 HTTPS）。网站里具体有什么、在浏览器中有哪些不同的行为，请参阅 [Web](web.md)。

它还会写出 `version.json`，记录本次构建的版本及其版本说明（取自 `CHANGELOG.md` 中的对应小节）。页面中的 `platform/update` 会读取它：如果页面比网站上的版本旧，就会提示用户重新加载（见[自动更新](#自动更新)）。

## 自动更新

桌面应用可以像使用 Sparkle 的 Mac 应用那样自我更新：检查更新源（feed）上有没有新版本，显示版本说明，下载新版本（如果有从当前版本出发的增量包，就只下载变化的部分），验证它确实由你的密钥签名，然后安装并重新启动。手机应用通过应用商店更新，两次商店发布之间，它的代码还可以通过无线方式更新（[见下文](#手机应用代码的更新)）；Web 应用则在网站发布新版本后重新加载页面。

### 配置

首先生成用于签名更新的密钥对（只需一次）：

```sh
asuka update keygen
```

它会把私钥 `asuka-update.key` 和公钥 `asuka-update.pub` 写到你的配置目录下的 `asuka/update-keys` 中（可以用 `--out` 换一个位置），并打印出需要添加到 `asuka.toml` 的内容。私钥不要放进仓库，而应该保存在密码管理器和 CI 的 secrets 里。已安装的应用只接受由这把私钥签名的更新：一旦丢失，这些应用就再也无法更新；而拿到它的人，则可以向你的用户推送任意代码。

```toml
[updates]
publicKey = "…the contents of asuka-update.pub…"
github = "you/notes"
```

| 键 | 说明 |
|---|---|
| `publicKey` | `asuka-update.pub` 的内容，会编译进应用 |
| `github` | `owner/name`：一个公开仓库，更新文件放在它以 `v1.2.0` 这样的标签命名的 Release 中；应用读取最新 Release 里的更新 |
| `tagPrefix` | Release 标签的前缀（默认 `v`）。换成别的前缀（如 `desktop-v`）后，仓库的最新 Release 就可以留给别的产品（比如一个 CLI）：应用会改为通过 GitHub API 查找带有该前缀的最新 Release |
| `url` | 代替 `github`：一个提供这些文件的 HTTPS 目录（S3 或 R2 存储桶、CDN、你自己的服务器）；应用读取 `url/update-<target>.json` |
| `feed` | 你自己的服务器，应用改为向它询问更新（文件仍然放在 `url`）：见[自建更新服务器](#自建更新服务器) |
| `s3` | 提供 `url` 的存储桶，`asuka publish` 会上传到这里：`bucket`、`prefix`（所在目录）、`region`、`endpoint`（R2、MinIO、RustFS 的端点；默认是 Amazon S3）、`pathStyle` |
| `privateKey` | 私钥的路径（`~/` 表示主目录），在你自己的机器上构建时使用 |
| `changelog` | 一个 Markdown 文件，其中的 `## 1.2.0`（或 Keep a Changelog 格式的 `## [1.2.0] - 2026-11-13`）小节就是版本说明；默认是 `CHANGELOG.md`（如果存在），此时它必须包含当前版本的小节 |
| `deltas` | 为之前的多少个版本生成增量包（默认 3；0 表示不生成） |

在 CI 和测试中，也可以用环境变量设置这些值：`ASUKA_UPDATE_PRIVATE_KEY`（私钥本身，或私钥文件的路径）、`ASUKA_UPDATE_PUBLIC_KEY` 和 `ASUKA_UPDATE_URL`（优先于 `publicKey` 和 `url`）。

### 在应用中

`platform/update` 的 `UpdateWindow` 就是更新窗口：在应用的主窗口里放一次即可，它不占用任何空间。它的 `AppMenu` 会添加“Check for Updates…”菜单项：在 Mac 上位于应用菜单的“关于”之后，在 Windows 和 Linux 上位于帮助菜单中。`CheckForUpdates` 是单独的这一个菜单项，可以放进你自己的菜单或托盘图标的菜单。

```asuka
import platform/update

app {
  Window {
    title: "Notes"
    update.UpdateWindow { icon: "logo.png" }  // assets/ 中的一张图片
    MenuBar { update.AppMenu() }
    Text("Notes")
  }
}
```

它会在启动 10 秒后检查一次，之后每天检查一次（由它的 `interval` 决定）。发现新版本时，窗口会显示版本说明，并提供 **Install Update**、**Remind Me Later** 和 **Skip This Version** 三个按钮（跳过之后，后台检查不会再提示这个版本，但仍会提示下一个版本），以及一个“Automatically download and install updates in the future”选项：勾选后，之后检查到的更新会直接安装、不再询问，并在下次启动时生效。安装过程中会显示下载进度，完成后显示 **Relaunch Now**。`update.checkForUpdates()` 执行一次由用户主动发起的检查（比如通过菜单项或按钮）：这时如果应用已是最新版本或者无法自我更新，窗口也会明确告诉用户。`automaticChecks()`、`setAutomaticChecks(on)`、`automaticDownloads()`、`setAutomaticDownloads(on)`、`lastCheck()` 和 `skippedVersion()` 对应用户的这些选择（通过 platform/storage 保存在设备上），可以用来做设置页面；`UpdateWindow { automaticChecks: false }` 在用户打开之前不做后台检查。窗口里的文字由 Asuka 提供，会跟随应用的语言。

如果应用想用自己的界面，可以使用 `check()`、`Release.install` 和 `relaunch()`，或者读取更新器的状态 `update.updater`。它是一个 store，其中的 `phase` 表示检查中、有可用更新、下载中（附带 `downloaded` 和 `total`）、准备就绪等阶段：

```asuka
import platform/update

component UpdateBanner {
  state found: update.Release? = none
  state done = 0.0

  task {
    do {
      found = try await update.check()  // none：已是最新版本
    } catch e {
      print(e.message)
    }
  }

  if let r = found {
    Row {
      gap: 8
      Text("Notes {r.version} is out")  // r.notes：Markdown；还有 r.date、r.size
      Button("Install") {
        on press {
          do {
            try await r.install(progress: (got, total) => { done = float(got) / float(total) })
            update.relaunch()  // 先退出（on quit 可以取消），再启动新版本
          } catch e {
            print(e.message)
          }
        }
      }
      if done > 0 { Progress { value: done } }
    }
  }
}
```

`await update.unsupported()` 会告诉你应用为什么不能自我更新；能更新时返回 none。不能更新的情况有：开发构建，或者没有配置 `updates` 的构建（`.notConfigured`）；由系统包管理器（`.deb`、`.rpm`）、Flatpak、Snap、Mac App Store、Microsoft Store 或 Windows 的 MSI 安装的应用（`.managed`：由它们负责更新）；直接在磁盘映像里运行，或在下载位置运行、被 macOS 做了路径随机化（translocation）的 Mac 应用（`.translocated`：需要用户把它移到“应用程序”文件夹）；所在文件夹用户没有写权限（`.notWritable`）；在手机上（`.notAvailable`）。遇到这些情况，窗口不会在后台检查，用户手动检查时则会说明原因。

`update.setChannel("beta")` 让应用也接收某个渠道的预发布版本，适合那些选择加入 beta 的用户。一个版本属于哪个渠道，取决于其预发布标识中的字母部分（`1.4.0-beta.2` 属于 `beta`）；`"*"` 表示接收所有预发布版本。正式版本在每个渠道都会推送。`update.setFeed(url)` 让应用读取 `asuka.toml` 之外的另一个更新源（比如按用户账号选定的）：可以是清单的 URL、GitHub Releases，或者带有 `{target}`、`{version}` 和 `{channel}` 的服务器 URL；签名验证照常进行。`update.compareVersions(a, b)` 按更新器的规则比较两个版本。

在 Web 上没有什么需要安装：`check()` 会绕过浏览器缓存读取网站的 `version.json`，有新版本时，`relaunch()` 会让它的 service worker（浏览器一直在后台安装它）接管，然后重新加载页面。

在测试中，和手机一样没有 update 模块；`update.fakeHost(update.FakeApp(…))` 会让测试像已安装的应用那样应答，并提供更新源里的文件（`host.serve(update.Served(url:, file:))`）；`host.log()` 会告诉你它下载和安装了什么。

### 构建与发布

配置了 `updates` 并提供了私钥之后，`asuka build --target mac`、`windows` 或 `linux` 会在构建产物旁边的 `dist/updates` 中写出：

- `notes-1.2.0-<target>.tar.gz`：安装后形态的应用，已签名（对其 SHA-256 做 Ed25519 签名）。在 Mac 上是应用包（bundle），在 Windows 上是文件夹里的全部内容，在 Linux 上就是构建出的那个 `.tar.gz`。target 有 `darwin-arm64`、`darwin-amd64`、`windows-amd64`、`windows-arm64`、`linux-amd64` 和 `linux-arm64` 几种。
- 从之前已发布的版本到当前版本的增量更新，命名为 `notes-1.1.0-to-1.2.0-<target>.delta`。构建时会按已发布清单中记录的位置下载旧版本（同时验证签名），然后写出差异：哪些文件可以直接从已安装的应用中移动或复制，改动过的文件的 bsdiff 补丁，以及其余文件的完整内容。应用只会下载针对自己当前版本的增量包；如果增量更新失败（比如应用在安装后被改动过），就改为下载完整的归档。第一个版本没有增量包。
- 在 Linux 上还有构建出的 AppImage，同样已签名：从 AppImage 运行的应用用它代替归档（清单里的 `appimage`），它还带有相对之前发布版本的 AppImage 的增量（`notes-1.1.0-to-1.2.0-linux-amd64.AppImage.delta`）：应用用自己版本对应的增量，从自身的文件做出新的 AppImage，再用 AppImage 的签名校验，失败时才下载完整的 AppImage（增量针对的是解压后的 AppImage 内容：改了代码，增量大致和归档的增量一样小，而不是改动之后的整段 AppImage）；以及供 AppImageUpdate 使用的 `.zsync`。用 GitHub 时它以版本命名（`notes-1.2.0-linux-amd64.AppImage.zsync`，AppImage 会在最新的 release 里找它）；用 `url` 时它不带版本号（`notes-linux-amd64.AppImage.zsync`，某个渠道的是 `notes-linux-amd64-beta.AppImage.zsync`），和清单一起最后上传。如果用了你自己的 `tagPrefix`，AppImage 里不写更新信息，因为这个仓库的最新 release 可能是别的东西（比如 CLI）的。
- `update-<target>.json`：清单，包含版本号、版本说明、日期，归档和各增量包的 URL、大小和签名，以及之前的各个版本（用于生成下一次的增量包）。预发布版本的清单是 `update-<target>-beta.json`，只有处在该渠道的应用才会读取。

没有私钥时，构建只生成应用本身，不写任何更新文件，并会提示这一点。`--version 1.2.0` 可以构建与 `asuka.toml` 中不同的版本（CI 会从标签中取版本号）。Windows 的文件夹和 Linux 的前缀中还会多出一个 `.asuka-files`，列出这个版本安装了哪些文件。这样下次更新时，就能删掉新版本中已不再需要的文件，同时不会碰你自己放进去的任何文件。

`asuka publish` 会构建并上传这些文件，连同这次构建用于分发的安装包（Mac 的 `.zip` 和 `.dmg`；Windows 的安装程序、`.zip`、`.msi` 和 `.msix`；Linux 的 `.deb`、`.rpm`、AppImage 和 Flatpak 包，它的 `.tar.gz` 本身就是更新包）。清单最后上传，确保应用读到清单时，清单里引用的文件都已经就位：

```sh
asuka publish --target mac --sign "Developer ID Application: …" --notarize asuka
asuka publish --target mac --arch amd64 --sign "Developer ID Application: …" --notarize asuka
asuka publish --target windows --arch arm64
asuka publish --target linux --draft
```

- 配置了 `github` 时，上传到该版本标签（`v1.2.0`）对应的 Release，需要先登录 [GitHub CLI](https://cli.github.com)（`gh auth login`，或者设置 `GH_TOKEN`）。如果 Release 还不存在，会先创建为草稿，再发布；预发布版本会以 prerelease 的形式发布，使用自定义的 `tagPrefix` 时则不会被标记为最新（latest）。`--draft` 让 Release 保持草稿状态，等所有平台都上传完再发布（`gh release edit v1.2.0 --draft=false`），因为应用只会检查最新的已发布 Release。
- 配置了 `s3` 时，上传到存储桶，清单会带上 `Cache-Control: no-cache`（因为清单的文件名在各个版本之间保持不变）。凭据取自 `AWS_ACCESS_KEY_ID`、`AWS_SECRET_ACCESS_KEY`（以及 `AWS_SESSION_TOKEN`），区域依次取 `s3.region`、`AWS_REGION` 或 `us-east-1`（R2 也接受这个值）；R2、MinIO、RustFS 等兼容服务的地址用 `s3.endpoint`（或 `AWS_ENDPOINT_URL`）指定，桶名写在 URL 的路径里（`pathStyle`，设置了 endpoint 时默认如此；MinIO 和 RustFS 在没有配置自己的域名时只接受这种形式）。不需要其他任何工具。
- 只配置了 `url` 时，需要你自己把 `dist/updates` 上传过去，同样要最后上传清单，并保留之前版本的文件。

### 自建更新服务器

配置了 `feed` 后，应用会改为向你的服务器询问更新。URL 中的 `{target}`、`{version}`（应用当前运行的版本）和 `{channel}` 会被替换为实际的值：

```toml
[updates]
publicKey = "…"
url = "https://downloads.example.com/notes"
feed = "https://api.example.com/updates?target={target}&version={version}&channel={channel}"
```

没有新版本时，服务器返回 `204 No Content`（或 404）；否则返回一份清单，也就是 `asuka build` 写出的那种 JSON：

```json
{
  "version": "1.2.0",
  "notes": "- Faster sync.\n- Fixed the sidebar.",
  "date": "2026-11-13T09:00:00Z",
  "url": "https://downloads.example.com/notes/notes-1.2.0-darwin-arm64.tar.gz",
  "size": 9123456,
  "signature": "…base64…",
  "deltas": [
    {"from": "1.1.0", "url": "https://…/notes-1.1.0-to-1.2.0-darwin-arm64.delta", "size": 21432, "signature": "…"}
  ]
}
```

`asuka build` 会为 `url` 写出这些文件。你可以原样提供它写出的内容，也可以按自己的需要在多份清单之间挑选（比如分阶段发布，或者按账号分配渠道）。签名都是 `asuka build` 生成的，服务器只负责挑选。

### 各平台如何完成更新

- macOS：新的应用包会先经过检查（代码签名有效，与正在运行的应用属于同一团队且标识符相同，并去掉隔离属性），然后放在应用旁边，等应用退出——不管以什么方式退出。随后由一个辅助进程把它换到旧应用的位置；如果应用请求了重新启动，就通过 Launch Services 打开新版本，这样程序坞（Dock）里只会保留一个图标。应用所在的文件夹必须是用户可写的：管理员用户可以放在 `/Applications`，否则放在 `~/Applications`。
- Windows：在应用运行期间替换文件夹中的各项内容。每一项都先重命名挪到一边，只要有一项替换不了，就全部恢复原状；正在运行的 `.exe` 会被重命名（Windows 允许这样做），并在下次启动时删除。文件夹必须属于当前用户（不能放在 `Program Files` 下）：要么是安装程序装的（`%LOCALAPPDATA%\Programs\<Name>`），要么是解压在用户目录中的 `.zip`；更新后，“已安装的应用”里显示的就是更新后的版本。MSIX 则通过 Microsoft Store 或应用安装程序更新；MSI 装的应用由下一个版本的 MSI 更新，按第一次的方式部署（按机器安装的应用，文件归 Windows Installer 管，所在文件夹只有管理员能写）。
- Linux：在 tar 包解压到的前缀（例如 `~/.local`）中，只替换应用自己的文件（`bin/notes`、`share/notes/`、desktop 文件、图标、metainfo 和 MIME 类型），每个文件都通过重命名替换，然后刷新桌面缓存（`update-desktop-database`、`update-mime-database`）。AppImage：新的 AppImage 先在它旁边由增量做出（或者下载）并校验，再通过重命名替换原来的文件（无论用户给它起了什么名字，只要放在用户可写的文件夹里，比如 `~/Applications`）；重启时运行新的 AppImage，如果原来是解压运行的（`--appimage-extract-and-run`），新的也会解压运行。Flatpak、Snap 或发行版的软件包则通过各自的渠道更新，这时应用不会自我更新。

### 手机：应用代码的更新

在两次商店发布之间，手机应用（以及 Apple TV 和 Apple Watch 应用）可以像 Expo 的更新那样，通过无线方式更新它的代码：更新的是应用的 Asuka 代码，由核心的虚拟机代替编译进构建里的代码来运行，并用与桌面更新相同的密钥签名。在 asuka.toml 中配置了 `[updates]` 的构建会接收这些更新：

```sh
asuka build --target ios --update        # 写入 dist/updates：签名后的更新及其清单
asuka publish --target ios --update      # 生成更新，并上传到 [updates] 指定的位置
```

`--target android` 生成 Android 的更新，Android TV 也会接收（它们是同一个构建）；`--target tvos` 生成 Apple TV 的更新，放在 `dist/tvos/updates`；`--target watchos` 生成 Apple Watch 的更新，放在 `dist/watchos/updates`；`--target wearos` 生成 Wear OS 手表的更新，放在 `dist/wearos/updates`。每个平台的更新各自独立：一个更新只为一个平台的构建而做，清单也以该平台命名（`update-tvos-<指纹>.json`），所以 iPhone 永远不会接收 Apple TV 或手表的更新，它们也不会接收 iPhone 的。一处改动要发到哪些平台，就为每个平台各发布一次。

一个更新只适用于它所依据的那些原生部分相同的构建，也就是它们的*指纹*：由 CLI 的版本、平台、构建所包含的宿主部件（`Video` 的播放器、`WebView` 的 WebKit，即应用实际显示的那些）、应用导入的包和应用自身的平台代码、构建链接的内置函数、应用的资源以及 asuka.toml（版本号和构建号除外）计算得出。Apple TV 构建的指纹和 iPhone 构建的不同：它的宿主部件更少，而且只有声明支持 tvOS 的包才会被编译进去；手表构建也是如此，它的宿主是手表自己的。需要更多东西的更新（新的平台包或资源、新的权限、构建里没有显示过的元素）要留给下一次商店构建：它的清单写的是一个没有任何已安装构建拥有的指纹，因此不会发给任何设备。

在应用里，`update.UpdateWindow()` 会在启动后不久检查一次，之后每天检查一次，下载找到的更新，下次启动时运行；手机上不会显示窗口。`update.check()`、`Release.install()` 和 `relaunch()`（立即运行）可以手动完成这些步骤，`update.version()` 返回当前运行的版本（`1.4.0+1764150000`：`+` 后面是更新的编号）。如果一个更新连续两次在启动后的最初几秒内结束（启动时崩溃就是这样），应用会回到构建自带的代码，并且不再接收这个更新。在 Apple TV 上，更新保存在应用的缓存目录里，tvOS 可能会在应用没有运行时清掉它：这时应用会运行构建自带的代码，直到再次下载到这个更新。

在下一次商店构建把它编译进去之前，更新的代码运行得比编译后的代码慢一些（只是应用自己的逻辑：布局、信号和视图仍然是原生的）。请遵守应用商店的规则：Apple 允许应用下载不改变其主要用途的解释执行代码，App 审核则禁止加入审核时没有看到的功能（2.5.2、2.5.19）；Google Play 允许在解释器中运行的代码。更新适合用来修复问题和做小的改动。

## 嵌入现有应用

Asuka 应用可以嵌入用 Xcode 或 Android Studio 开发的应用中：某个功能用 Asuka 写一次，就能在原生应用里展示出来。（在 Web 上，构建出的应用运行在你自己页面中的某个元素里，见 [Web](web.md)。）

**iOS。** `asuka build --target ios --xcframework` 会生成 `dist/AsukaApp.xcframework`，其中包含应用本身，同时支持真机和模拟器，并附带 Swift 模块接口和应用的资源。把它添加到你的 target 中（Embed & Sign），然后像展示任何视图控制器一样展示这个 Asuka 应用：

```swift
import AsukaApp

present(AsukaViewController(), animated: true)
// 也可以 push 它、把它作为一个标签页，或者作为窗口的根视图控制器
```

使用了 `platform/sqlite` 的应用，SQLite 就在这个 framework 里，符号只属于它自己：即使你的应用也有一份 SQLite，两者也互不干扰。

**Android。** `asuka build --target android --aar` 会在 `dist/maven` 中生成一个 Maven 仓库，其中包括：每个 ABI 下的应用库、应用的资源，以及已声明好的 `AsukaActivity`，它的依赖（Material、AndroidX）都写在 POM 里；旁边还有应用用到的可选模块（`platform/push`、`platform/maps`）；如果应用使用了 `platform/sqlite`，SQLite 就在应用的库里。添加这个仓库和命令打印出的依赖，然后启动这个 activity：

```kotlin
// settings.gradle.kts
dependencyResolutionManagement { repositories { maven { url = uri("path/to/dist/maven") } } }
// app/build.gradle.kts
dependencies { implementation("dev.asuka.counter:counter:1.0.0") }
// 在任意位置
startActivity(Intent(this, dev.asuka.AsukaActivity::class.java))
```

嵌入的部分就是一个完整的 Asuka 应用，和独立构建时一样只挂载一次。`asuka.toml` 中那些针对整个应用的设置（图标、URL scheme、分享目标、小组件、权限说明文字），需要由外层的原生应用在它自己的项目中设置。

## 崩溃报告的符号

原生崩溃的调用栈帧只是应用二进制中的地址；崩溃收集服务（或 App Store Connect、Google Play）要借助构建时的符号，才能把它们还原成函数名和行号。应用没有捕获的错误由 Asuka 报告，并附带错误消息，与有没有符号无关。

**iOS。** `asuka build --target ios` 构建应用时会带上调试信息，并像 Xcode 归档那样，为每个二进制（应用本身、带分享面板时的 framework、各个扩展）生成 dSYM，然后剥离二进制中的符号。dSYM 放在 `.ipa`（或模拟器的 `.app`）旁边的 `dist/<Name>.dSYMs` 中，符号也打包进了 `.ipa`（`Symbols/`），因此 App Store Connect 和 Xcode 的 Organizer 显示崩溃时会自动完成符号化。把 dSYM 上传到你使用的崩溃收集服务：

```sh
sentry-cli debug-files upload --org ORG --project PROJECT dist/Notes.dSYMs
# Crashlytics 的工具，随它的 SDK 提供：
upload-symbols -gsp GoogleService-Info.plist -p ios dist/Notes.dSYMs
```

**Android。** `asuka build --target android` 会为 Gradle 保留应用的符号表。Gradle 打包时会剥离这些库的符号，并把符号连同 R8 对 Kotlin 代码的重命名映射一起放进 `.aab`。Google Play 会借助它们符号化原生崩溃和 ANR，并对调用栈进行反混淆。如果要上传到崩溃收集服务，`.aab` 旁边也各有一份：`dist/<Name>-native-debug-symbols.zip` 和 `dist/<Name>-mapping.txt`。

```sh
sentry-cli debug-files upload --org ORG --project PROJECT dist/Notes-native-debug-symbols.zip
sentry-cli upload-proguard --org ORG --project PROJECT dist/Notes-mapping.txt
```

**Mac、Windows、Linux 和 Web。** 应用构建时不带调试信息，在 Windows 和 Linux 上还去掉了符号表（Mac 的二进制文件保留全局符号）：崩溃报告里的每一帧是一个二进制文件加一个偏移量，二进制文件里有名字的地方会带上名字。没有需要上传的符号。

请保留每个发布版本的符号，因为崩溃只能用它所在构建的符号来符号化。崩溃报告本身的说明见[设备](device.md#崩溃报告platformcrash)。

## 可复现构建

发布构建是可复现的：同样的源码，用同一版本的 Asuka 和同样的编译器（Xcode、Android NDK、Zig、系统自带的 C 编译器）构建，在每个平台上得到的字节都完全相同，不管是哪台电脑构建、项目和 checkout 放在哪里、什么时候构建。因此，更新的增量包里只有真正改动的部分（AppImage 的、桌面应用的、手机上应用代码的更新），任何人也都能验证一个发布版本确实由它的源码构建而来：重新构建一次，比较结果即可。

发布构建里记录的文件名是项目里的写法（`app.asuka`、`platform/http/http.asuka`），而不是它们在构建机器上的路径，错误的调用栈里显示的也是这种写法。构建中需要写日期的地方（`.tar.gz`、`.deb`、`.rpm`、AppImage 和 `.zip` 里的文件，Linux 应用 metainfo 里的 release，Web 的 `version.json`，手机构建判断代码更新新旧时用的时间）都按照 [reproducible-builds.org](https://reproducible-builds.org/docs/source-date-epoch/) 的约定，取 `SOURCE_DATE_EPOCH`（自 1970 年起的秒数）。没有设置时，取应用所在 git 仓库最后一次提交的时间；不在仓库里时，取应用文件中最新的修改时间；无论如何都不会是构建运行的时间。如果是在没有仓库的源码上构建（比如某个标签的归档），请设置它：

```sh
SOURCE_DATE_EPOCH=1767225600 asuka build --target linux
sha256sum dist/linux-amd64/*.deb    # 不管在哪里构建这个版本，结果都一样
```

每次构建仍会不同的，是那些记录了生成时间、构建无法自行决定的内容：

- **Apple 的签名。** 用证书签名（`.ipa`、用你的 Apple Development 证书签名的模拟器构建、用 Developer ID 签名的 Mac 应用）会记下签名的时间，公证还会加上 Apple 的票据。临时签名（不带 `--sign` 的 Mac 构建）不含时间。要比较签过名的二进制文件，可以先复制一份，用 `codesign --remove-signature` 去掉签名再比较。
- **Mac 的 `.dmg`。** `hdiutil` 每次都会给磁盘映像一个新的标识符和它自己的日期。旁边的 `.zip` 是可复现的。
- **Windows 的签名**，由时间戳服务器加盖时间戳（`ASUKA_WINDOWS_TIMESTAMP`）。
- **Linux 的 OpenPGP 签名**：签名的 `.rpm` 和 AppImage，以及 apt 和 dnf 软件源的元数据，都记录了签名的时间。

## 发布之前

正式发布之前，请先在用户实际使用的环境里运行一遍发布构建：

- 在手机上：iOS 用 `--distribution development` 构建；Android 用 Play 内部测试轨道上的构建（`asuka publish --target android --track internal`），这样安装的就是 Play 根据 `.aab` 生成的 APK。TestFlight 和 Play 内部测试还能发现模拟器上发现不了的问题。
- 在 Mac 上：在另一台 Mac 上下载签名并公证过的 `.dmg`，把应用拖到“应用程序”文件夹后运行（Gatekeeper 检查的正是下载来的文件）；`spctl --assess --type execute -vv Notes.app` 可以告诉你 Gatekeeper 会如何判定它。
- 在 Windows 和 Linux 上：在一台从未装过这个应用的机器上运行文件夹、安装程序或 MSI，Linux 上则是 `.deb`、`.rpm`、AppImage、`.tar.gz` 或 Flatpak（Linux 需要 GTK 4.14 和 libadwaita 1.5 或更高版本）。
- 在 Web 上：通过 HTTPS 提供构建好的网站，并在你支持的每个浏览器中测试。

## 在 CI 中

下面这个 GitHub Actions 工作流会在你推送 `v1.2` 这样的标签时构建两个应用：用 `asuka publish` 把 iOS 构建上传到 TestFlight，把 Android 构建上传到 Play 的内部测试轨道；每个构建一上传完，就把 `.ipa` 或 `.aab` 附加到该标签对应的 GitHub Release 草稿上。等你准备好了，再发布这个草稿。（手动运行时，构建只会作为这次运行的 artifact 保存。）这个工作流假定应用位于仓库的根目录。第一次上传请手动完成：应用在 Play 上还没有任何上传记录时，Play 不接受通过 API 上传。

```yaml
# .github/workflows/release.yml
name: release
on:
  push:
    tags: ["v*"]
  workflow_dispatch:
permissions:
  contents: write # 用于把构建附加到标签对应的 Release
env:
  ASUKA_VERSION: 0.1.0 # 应用所用的 Asuka 版本

jobs:
  release:
    if: startsWith(github.ref, 'refs/tags/')
    runs-on: ubuntu-latest
    steps:
      - run: gh release create "$GITHUB_REF_NAME" --draft --generate-notes --verify-tag
        env:
          GH_TOKEN: ${{ github.token }}
          GH_REPO: ${{ github.repository }}

  ios:
    needs: release
    if: ${{ !failure() && !cancelled() }} # 手动运行时也会执行（这时 release 任务会被跳过）
    runs-on: macos-latest
    steps:
      - uses: actions/checkout@v4
      - name: the asuka CLI, at the app's version of Asuka
        run: |
          curl -fsSL https://asuka.egoist.dev/install.sh | sh
          echo "$HOME/.asuka/bin" >> "$GITHUB_PATH"
      - name: the distribution certificate and the profile
        env:
          CERTIFICATE: ${{ secrets.IOS_CERTIFICATE }}
          CERTIFICATE_PASSWORD: ${{ secrets.IOS_CERTIFICATE_PASSWORD }}
          PROFILE: ${{ secrets.IOS_PROFILE }}
        run: |
          KC=$RUNNER_TEMP/signing.keychain-db
          PW=$(openssl rand -hex 16)
          security create-keychain -p "$PW" "$KC"
          security set-keychain-settings -lut 3600 "$KC"
          security unlock-keychain -p "$PW" "$KC"
          echo "$CERTIFICATE" | base64 --decode > $RUNNER_TEMP/certificate.p12
          security import $RUNNER_TEMP/certificate.p12 -k "$KC" -P "$CERTIFICATE_PASSWORD" -T /usr/bin/codesign
          security set-key-partition-list -S apple-tool:,apple: -k "$PW" "$KC"
          security list-keychains -d user -s "$KC" $(security list-keychains -d user | tr -d '"')
          echo "$PROFILE" | base64 --decode > $RUNNER_TEMP/app.mobileprovision
          # 如果设置了 shareTarget，还要把扩展的描述文件安装到 asuka 查找的位置：
          # mkdir -p ~/Library/MobileDevice/Provisioning\ Profiles
          # echo "$SHARE_PROFILE" | base64 --decode > ~/Library/MobileDevice/Provisioning\ Profiles/share.mobileprovision
      - name: build, and upload to TestFlight
        env:
          ASUKA_ASC_KEY_ID: ${{ secrets.ASC_KEY_ID }}
          ASUKA_ASC_ISSUER_ID: ${{ secrets.ASC_ISSUER_ID }}
          ASUKA_ASC_KEY: ${{ secrets.ASC_KEY }}
        run: asuka publish --target ios --profile $RUNNER_TEMP/app.mobileprovision --no-wait
      - uses: actions/upload-artifact@v4
        with: { name: ios, path: dist/*.ipa }
      - name: attach to the tag's release
        if: startsWith(github.ref, 'refs/tags/')
        env:
          GH_TOKEN: ${{ github.token }}
          GH_REPO: ${{ github.repository }}
        run: gh release upload "$GITHUB_REF_NAME" dist/*.ipa --clobber

  android:
    needs: release
    if: ${{ !failure() && !cancelled() }}
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - uses: actions/setup-java@v4
        with: { distribution: temurin, java-version: 17 }
      - uses: android-actions/setup-android@v3
        with: { packages: platform-tools }
      - name: an NDK
        run: sdkmanager "ndk;27.1.12297006"
      - name: the asuka CLI, at the app's version of Asuka
        run: |
          curl -fsSL https://asuka.egoist.dev/install.sh | sh
          echo "$HOME/.asuka/bin" >> "$GITHUB_PATH"
      - name: the upload key
        env:
          KEYSTORE: ${{ secrets.ANDROID_KEYSTORE }}
        run: echo "$KEYSTORE" | base64 --decode > $RUNNER_TEMP/upload.jks
      - name: build, and upload to Play's internal test track
        run: asuka publish --target android --track internal
        env:
          ASUKA_KEYSTORE: ${{ runner.temp }}/upload.jks
          ASUKA_KEYSTORE_PASSWORD: ${{ secrets.ANDROID_KEYSTORE_PASSWORD }}
          ASUKA_PLAY_SERVICE_ACCOUNT: ${{ secrets.PLAY_SERVICE_ACCOUNT }}
      - uses: actions/upload-artifact@v4
        with:
          name: android
          path: dist/*.aab
      - name: attach to the tag's release
        if: startsWith(github.ref, 'refs/tags/')
        env:
          GH_TOKEN: ${{ github.token }}
          GH_REPO: ${{ github.repository }}
        run: gh release upload "$GITHUB_REF_NAME" dist/*.aab --clobber
```

这个工作流需要以下 secrets（在 Settings › Secrets and variables › Actions 中添加），文件要先转成 base64（`base64 -i file | pbcopy`）：

- `IOS_CERTIFICATE`：你的 Apple Distribution 证书及其私钥，即从“钥匙串访问”中导出的 `.p12`；`IOS_CERTIFICATE_PASSWORD` 是导出时设置的密码。
- `IOS_PROFILE`：应用的 App Store 描述文件，从 developer.apple.com 下载（如果设置了 `shareTarget`，`SHARE_PROFILE` 是分享扩展的描述文件）。
- `ASC_KEY_ID`、`ASC_ISSUER_ID` 和 `ASC_KEY`（`.p8` 文件的内容）：一个具有 App Manager 角色的 App Store Connect API 密钥，在 Users and Access › Integrations 中创建。
- `ANDROID_KEYSTORE`：上传密钥的 `.jks` 文件；`ANDROID_KEYSTORE_PASSWORD` 是它的密码（如果密钥的密码与之不同，再加上 `ASUKA_KEY_PASSWORD`）。
- `PLAY_SERVICE_ACCOUNT`：Google Cloud 服务账号的 JSON 密钥，该账号需要在 Play Console 的 Users and permissions 中受邀，并拥有发布到测试轨道的权限。

CLI 用它自带的那个版本的 Asuka 构建应用，所以安装的 CLI 版本必须是应用所用的 Asuka 版本，也就是安装脚本读取的 `ASUKA_VERSION`；把应用迁移到更新的 Asuka 时，记得同时调高它。每个构建的编号都是商店中现有最大编号加一，所以打标签之前不需要手动递增任何东西；`--no-wait` 让 iOS 任务在 Apple 收到上传后就结束，而不必等到处理完成。App Store 只接受用较新版本 Xcode 构建的包；如果 runner 默认的 Xcode 太旧，可以用 `sudo xcode-select -s /Applications/Xcode_<version>.app` 切换版本。

### 桌面端

把下面这些任务加到同一个工作流中，就能为该标签构建桌面应用，并附加到它的 Release 草稿上：Mac 版分别为 Apple 芯片和 Intel 构建，用你的 Developer ID 签名并公证；Windows 版构建 x64 和 Arm 两种架构并签名；Linux 版构建 amd64 和 arm64 两种架构。Windows 和 Linux 版都在 Linux 上构建，所以一个 Ubuntu runner 就能全部完成。（这里的应用名为 Notes，产物的文件名取自 `asuka.toml` 中的 `name`。）

```yaml
  mac:
    needs: release
    runs-on: macos-latest
    steps:
      - uses: actions/checkout@v4
      - name: the asuka CLI, at the app's version of Asuka
        run: |
          curl -fsSL https://asuka.egoist.dev/install.sh | sh
          echo "$HOME/.asuka/bin" >> "$GITHUB_PATH"
      - name: the Developer ID certificate
        env:
          CERTIFICATE: ${{ secrets.MAC_CERTIFICATE }}
          CERTIFICATE_PASSWORD: ${{ secrets.MAC_CERTIFICATE_PASSWORD }}
        run: |
          KC=$RUNNER_TEMP/signing.keychain-db
          PW=$(openssl rand -hex 16)
          security create-keychain -p "$PW" "$KC"
          security set-keychain-settings -lut 3600 "$KC"
          security unlock-keychain -p "$PW" "$KC"
          echo "$CERTIFICATE" | base64 --decode > $RUNNER_TEMP/certificate.p12
          security import $RUNNER_TEMP/certificate.p12 -k "$KC" -P "$CERTIFICATE_PASSWORD" -T /usr/bin/codesign
          security set-key-partition-list -S apple-tool:,apple: -k "$PW" "$KC"
          security list-keychains -d user -s "$KC" $(security list-keychains -d user | tr -d '"')
      - name: build, sign and notarize
        env:
          ASUKA_APPLE_ID: ${{ secrets.APPLE_ID }}
          ASUKA_APPLE_PASSWORD: ${{ secrets.APPLE_APP_PASSWORD }}
          ASUKA_TEAM_ID: ${{ secrets.APPLE_TEAM_ID }}
        run: |
          asuka build --target mac --sign "Developer ID Application: Your Name (TEAMID)" --notarize env
          asuka build --target mac --arch amd64 --sign "Developer ID Application: Your Name (TEAMID)" --notarize env
      - name: attach to the tag's release
        env:
          GH_TOKEN: ${{ github.token }}
          GH_REPO: ${{ github.repository }}
        run: gh release upload "$GITHUB_REF_NAME" dist/*/*.zip dist/*/*.dmg --clobber

  windows-linux:
    needs: release
    runs-on: ubuntu-latest
    steps:
      - uses: actions/checkout@v4
      - uses: mlugg/setup-zig@v2 # 交叉编译应用
      - name: the asuka CLI, at the app's version of Asuka
        run: |
          curl -fsSL https://asuka.egoist.dev/install.sh | sh
          echo "$HOME/.asuka/bin" >> "$GITHUB_PATH"
      - name: osslsigncode, and the code signing certificate
        env:
          CERTIFICATE: ${{ secrets.WINDOWS_CERTIFICATE }}
        run: |
          sudo apt-get install -y osslsigncode
          echo "$CERTIFICATE" | base64 --decode > $RUNNER_TEMP/cert.pfx
      - name: Windows, x64 and Arm
        env:
          ASUKA_WINDOWS_CERT: ${{ runner.temp }}/cert.pfx
          ASUKA_WINDOWS_CERT_PASSWORD: ${{ secrets.WINDOWS_CERTIFICATE_PASSWORD }}
        run: |
          asuka build --target windows
          asuka build --target windows --arch arm64
      - name: Linux, amd64 and arm64
        run: |
          asuka build --target linux
          asuka build --target linux --arch arm64
      - name: attach to the tag's release
        env:
          GH_TOKEN: ${{ github.token }}
          GH_REPO: ${{ github.repository }}
        run: gh release upload "$GITHUB_REF_NAME" dist/*/*.zip dist/*/*.tar.gz dist/*/*.deb dist/*/*.rpm dist/*/*.AppImage --clobber
```

它们需要的 secrets：`MAC_CERTIFICATE` 是你的 Developer ID Application 证书及其私钥（一个 `.p12`），`MAC_CERTIFICATE_PASSWORD` 是它的密码；`APPLE_ID`、`APPLE_APP_PASSWORD`（App 专用密码，在 account.apple.com 生成）和 `APPLE_TEAM_ID` 供公证服务使用；`WINDOWS_CERTIFICATE` 是代码签名证书（一个 `.pfx`），`WINDOWS_CERTIFICATE_PASSWORD` 是它的密码。每次构建都把文件放在自己的目录里（`dist/darwin-arm64`、`dist/windows-amd64`、`dist/linux-arm64`），文件名包含应用名、版本、平台和架构，所以 Release 可以把它们全部并排收下；每次 Linux 构建的 Flatpak 清单打包的都是它自己的那一份。

如果[更新](#自动更新)发布在 GitHub 上，把 `asuka build` 换成 `asuka publish`，就会同时把每个平台的更新上传到该标签的 Release 草稿（由 `release` 任务创建），等所有平台都上传完再发布。具体做法是：把私钥添加为 secret（`gh secret set ASUKA_UPDATE_PRIVATE_KEY < asuka-update.key`），为这些任务提供 `ASUKA_UPDATE_PRIVATE_KEY` 和 `GH_TOKEN`，并按标签上的版本号构建：

```yaml
      - name: build, sign, notarize, and upload with its update
        env:
          ASUKA_UPDATE_PRIVATE_KEY: ${{ secrets.ASUKA_UPDATE_PRIVATE_KEY }}
          GH_TOKEN: ${{ github.token }}
          ASUKA_APPLE_ID: ${{ secrets.APPLE_ID }}
          ASUKA_APPLE_PASSWORD: ${{ secrets.APPLE_APP_PASSWORD }}
          ASUKA_TEAM_ID: ${{ secrets.APPLE_TEAM_ID }}
        run: asuka publish --target mac --draft --version "${GITHUB_REF_NAME#v}" --sign "Developer ID Application: Your Name (TEAMID)" --notarize env
```

Windows 和 Linux 的任务中则改为：

```yaml
        run: |
          for p in "windows" "windows --arch arm64" "linux" "linux --arch arm64"; do
            asuka publish --target $p --draft --version "${GITHUB_REF_NAME#v}"
          done
```

最后发布草稿（运行 `gh release edit v1.2.0 --draft=false`，或者在 Release 页面上操作），已安装的应用就会更新到这个版本。release 任务使用的标签由 `tagPrefix` 加版本号组成（`v1.2.0`）；`--version` 让构建的版本与标签保持一致，所以不必去改 `asuka.toml` 里的版本号。增量包以已发布的 Release 为基准生成，runner 会下载它（`GH_TOKEN` 可以放宽 GitHub API 的请求频率限制，使用 `tagPrefix` 时会用到这个 API）。

如果 Linux 任务要给 `.rpm` 和 AppImage 签名并写入 [apt 和 dnf 软件源](#签名的软件包与软件源)，它还需要 OpenPGP 密钥（`gh secret set ASUKA_LINUX_GPG_KEY < asuka-linux.key`）和存储桶的凭据：

```yaml
        env:
          ASUKA_LINUX_GPG_KEY: ${{ secrets.ASUKA_LINUX_GPG_KEY }}
          AWS_ACCESS_KEY_ID: ${{ secrets.R2_ACCESS_KEY_ID }}
          AWS_SECRET_ACCESS_KEY: ${{ secrets.R2_SECRET_ACCESS_KEY }}
        run: |
          for a in amd64 arm64; do
            asuka publish --target linux --arch $a --draft --version "${GITHUB_REF_NAME#v}"
          done
```

## 多语言

使用了[翻译目录](i18n.md)的应用不需要额外配置：`asuka build` 会向各个应用商店和系统声明应用支持的语言（iOS 和 macOS 上是 `CFBundleLocalizations` 和 `.lproj`，Android 上是 `locales_config`），这样用户就能在系统设置中为应用单独选择语言。Windows、Linux 和 Web 构建不声明语言：应用会根据用户的设置，从翻译目录中挑选语言来显示。应用名称和用途说明也可以翻译，只要在翻译目录中使用 `asuka.appName` 和 `asuka.NSCameraUsageDescription` 这样的键即可（见[打包](i18n.md#系统显示的内容)）。
