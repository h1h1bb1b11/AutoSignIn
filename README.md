# AutoSignIn

Windows 托盘小工具：每天定时帮你把 **Trae / WorkBuddy / 洛谷** 的签到打卡做完，顺便记录积分余额走势。

单文件 C++（Win32 + WinHTTP），不依赖任何第三方库，编译产物只有一个 exe。

## 功能

| 模块 | 说明 |
| --- | --- |
| Trae | 每日签到领积分；显示今日积分、余额、最快到期的积分包 |
| WorkBuddy | 每日签到；显示真实剩余积分（含平台奖励） |
| 洛谷 | 首页打卡；Cookie 只需粘贴一次，程序自己处理首页反爬挑战 |
| Buddy 伙伴旅行 | 按服务器状态自动派出 / 领取旅行奖励 |
| 积分监控 | Trae 与 WorkBuddy 各自独立计时：每次 15 分钟 + 0~7 分钟随机延迟（毫秒级）查一次并写入 CSV，走势图支持 3 小时 / 12 小时 / 24 小时 / 3 天 / 7 天 / 1 个月 / 全部；也可点「查询余额」手动查一次并入库 |

其他：每个模块一个独立按钮、可手动触发；关窗缩到托盘、右键托盘退出；单实例，不会开两个。
被服务端限流（`Too Many Requests` / HTTP 429）时，该模块会在 **40~80 分钟随机间隔** 后自动重试，状态栏显示「限流 MM:SS 后重试」倒计时，失败则继续排下一次。

## 构建

需要 MinGW-w64 的 `g++`（`winget install BrechtSanders.WinLibs.POSIX.UCRT`）。

```bat
cd cpp
build.bat
```

产物：`cpp\AutoSignIn.exe`。

## 运行

- 双击 `AutoSignIn.exe` 打开窗口，默认每天 09:00、22:00 各自动尝试一次（界面里可改）。
- 命令行自检：`AutoSignIn.exe --check`，跑一次并把结果写到 `logs\YYYY-MM-DD.log`。

### 凭证怎么来

- **Trae**：程序扫描本机 Trae 进程的调试端口，调用官方命令拿到 token，无需手工操作，保持 Trae 登录即可。
- **WorkBuddy**：用 WorkBuddy 自带的原生绑定解开本地凭证，保持 WorkBuddy 登录即可。
- **洛谷**：首次点「洛谷打卡」，按弹窗提示在浏览器 F12 → Application → Cookie 里复制 `__client_id` 和 `_uid` 粘贴一次，之后自动复用。

## 数据与隐私

所有凭证和记录都只存在 exe 同目录的本地文件里：

```
luogu.txt            洛谷 Cookie
token.txt            Trae token 缓存
config.ini           自动签到时间
credit_history.csv   积分采样记录
logs\                运行日志
```

这些文件都在 `.gitignore` 里，不会被提交。程序除各站点官方接口外不向任何地址发送数据。

## 免责声明

仅供个人账号自动化使用，效果等价于你自己在网页上点一下签到。使用前请自行确认不违反各平台的服务条款，风险自负。
