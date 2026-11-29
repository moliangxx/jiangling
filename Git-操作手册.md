# Git 操作手册（江灵 / JiangLing）

面向仓库所有者本人日常使用。仓库根：`D:\AndroidProject\JiangLing`（单仓库，四个子目录：`index/` 文档、`JiangLing_app/` 安卓端、`JiangLing_ctrl/` 主板固件、`JiangLing_vedio_idf/` 副板固件）。

命令在 Windows PowerShell 和 Git Bash 里都能直接跑；两者的差异会在用到时点出来。

---

## 0. 一分钟速查

```powershell
git pull --rebase origin main                        # 先对齐 Gitee
git add index/ JiangLing_ctrl/                       # 只加这次改的目录
git diff --cached --stat                             # 复核要提交什么
git commit -m "feat: 副板串口心跳接入"
git push origin main                                 # 推 Gitee
git push github main:repo-restructure                # 推 GitHub 的 repo-restructure 分支
```

---

## 1. 初始化

### 1.1 先确认身份（提交作者）

```powershell
git config --global user.name                  # 有输出就不用再设
git config --global user.email
git config --list --show-origin | Select-String "user\."   # 看这条配置到底来自哪个文件
```

一句话说明：Git 用这两个值写进每个提交，Gitee 会拿邮箱比对账号，邮箱错了推送会被 hook 拒绝（见 §7.2）。

设置（本机一次即可）：

```powershell
git config --global user.name "moliangxx"
git config --global user.email "你的 Gitee 绑定邮箱"
```

只对当前仓库生效就去掉 `--global`，在仓库根执行。

### 1.2 新建仓库

```powershell
cd D:\AndroidProject\JiangLing
git init -b main            # Git 2.28+ 直接用 main 作默认分支
```

老版本 Git 不认 `-b`，用两步：

```powershell
git init
git branch -M main          # 把默认分支从 master 改名成 main
```

想以后所有新仓库都默认 main：

```powershell
git config --global init.defaultBranch main
```

### 1.3 首次提交

```powershell
git add .                   # 仅在首次可以整体加：此时 .gitignore 已经写好
git status --short          # 确认没有 build/、.idea/ 混进来
git commit -m "chore: 初始化仓库"
```

一句话说明：首次提交前先落 `.gitignore`，否则后面要清洗历史（见 §7.5）。

> 本仓库**不要**再 `git init`。它已经有了完整历史（从原 App 仓库继承而来，根提交是 `ed6c8ba`）。在已有仓库里执行只会提示 `Reinitialized existing Git repository`，不会清空任何东西，但也没有意义。

---

## 2. `.gitignore`

### 2.1 本仓库的实际口径

根 `.gitignore` 分三块，原因如下：

| 块 | 忽略内容 | 为什么 |
|---|---|---|
| Android（`JiangLing_app/`） | `build/`、`.gradle/`、`.idea/`、`.kotlin/`、`local.properties`、`*.iml`、`.cxx/`、`.externalNativeBuild/`、`captures/`、`*.apk`、`*.aab`、`*.jks`、`*.keystore`、`*.hprof` | 全是本机编译/IDE 产物。`local.properties` 写死了本机 SDK 路径，进仓库别人拉下来直接报错；`*.jks`/`*.keystore` 是签名密钥，**绝不能推** |
| 固件（`JiangLing_ctrl/`、`JiangLing_vedio_idf/`） | `.pio/`、`.vscode/`、`build/`、`*.log`、`*.bin`、`*.elf`、`*.map` | `.pio/` 是 PlatformIO 的编译缓存和下载的框架包，体积大且可重建；`*.bin`/`*.elf` 是编译产物；`*.log` 是串口/编译日志，只对本机有意义 |
| 公共 | `.trae/`、`_cleanup_backup_*/`、`*.bak`、`.DS_Store`、`Thumbs.db` | 编辑器配置、整理仓库时的临时备份目录、系统垃圾文件 |

注意两个写出过问题的点：

- `build/` 不带前导 `/`，所以**任意层级**的 `build/` 目录都会被忽略，不只是根目录。这是故意的。
- `.vscode/` 整目录忽略，所以 `JiangLing_ctrl/.vscode/extensions.json` 这种"看起来该共享"的配置也不会进仓库。要共享扩展建议写进 README。

### 2.2 验证某个文件会不会被提交

```powershell
git check-ignore -v JiangLing_app/local.properties
```

一句话说明：命中规则时输出 `规则文件:行号:规则 路径`，没命中则无输出、退出码 1。这是最准确的判断方式，不要靠"看 .gitignore 猜"。

```powershell
git status --ignored --short
```

一句话说明：列出所有被忽略的路径（前缀 `!!`）。用来确认 `build/`、`.pio/` 确实被挡住了，而不是悄悄进了待提交列表。

```powershell
git ls-files | Select-String "\.idea|\.kotlin|\.pio|\.log$|local\.properties"
```

一句话说明：直接查"已经被跟踪的文件里有没有脏东西"，一个都不该有。

### 2.3 被误跟踪后退出索引（保留本地文件）

```powershell
git rm -r --cached .idea .kotlin
git rm -r --cached "JiangLing_app/build"
git commit -m "chore: 停止跟踪 .idea/.kotlin/build 产物"
```

一句话说明：`--cached` 只把文件从 Git 索引里摘掉，磁盘上的文件一个不删。摘完记得把对应规则补进 `.gitignore`，否则下次 `git add .` 又会加回来。

两个必须知道的副作用：

- 如果这些文件**已经推到远程**，别人 `git pull` 后本地那份会被删除（因为提交里带了删除动作）。重要文件先提醒对方备份。
- `git rm --cached` 只影响"以后"，**历史提交里仍然留着这些文件**。真要彻底清掉得重写历史（`git filter-repo`），那会改所有 commit hash，必须两个远程一起协调 + force push。本仓库在 `3d7f8dc`（"chore: 移除 .idea 与 .kotlin 缓存目录"）里做过一次索引层面的清理。

---

## 3. 远程仓库（增删改查）

本仓库当前真实配置（`git remote -v` 实测）：

```text
github  https://github.com/moliangxx/jiangling.git (fetch)
github  https://github.com/moliangxx/jiangling.git (push)
origin  https://gitee.com/moliangxx/jiangling.git (fetch)
origin  https://gitee.com/moliangxx/jiangling.git (push)
```

即：`origin` = Gitee，`github` = GitHub，都是 HTTPS。

### 3.1 查看

```powershell
git remote -v
```

一句话说明：每行末尾的 `(fetch)`/`(push)` 标出用途；同一 remote 出现两行 push 地址就是配了多推送目标（见 §4.2）。

```powershell
git remote show origin
```

一句话说明：顺带显示远程分支、本地分支跟踪关系，以及"push 时会推到哪"。

### 3.2 加第一个远程

```powershell
git remote add origin https://gitee.com/moliangxx/jiangling.git
```

一句话说明：`origin` 只是约定俗成的名字，Git 里没有任何特殊含义，取别的名字也能用。

### 3.3 加第二个远程

```powershell
git remote add github https://github.com/moliangxx/jiangling.git
```

一句话说明：再加一个名字即可，两个远程互不影响，各自独立 fetch/push。

### 3.4 改名

```powershell
git remote rename github gh
```

一句话说明：会同时改掉本地的远程跟踪分支（`refs/remotes/github/*` → `refs/remotes/gh/*`）。改完记得同步修改文档和脚本里写死的名字。

### 3.5 改地址（换仓库 / 换 HTTPS↔SSH）

```powershell
git remote set-url origin https://gitee.com/moliangxx/jiangling.git
git remote set-url github git@github.com:moliangxx/jiangling.git
```

一句话说明：只改地址，不动分支和跟踪关系。换 SSH 后要先把公钥加到 GitHub/Gitee，否则会卡在 `Permission denied (publickey)`。

### 3.6 删除

```powershell
git remote remove github
```

一句话说明：只是不再认识这个远程，本地提交和远程上的内容都不受影响。删错了重新 `add` 回来即可。

---

## 4. 双远程推送

### 4.1 做法 A：两个 remote 分别推（本仓库采用）

```powershell
git push origin main                  # → Gitee 的 main
git push github main:repo-restructure # → GitHub 的 repo-restructure
```

一句话说明：`本地分支:远程分支` 的写法可以把同一个本地分支推到不同名字的远程分支上。本仓库的 GitHub 侧因为历史原因（见 §7.4）走 `repo-restructure`，不碰 GitHub 的 `main`。

优点：

- 每个远程独立，报错里直接写清楚是哪个 URL 失败；
- 可以给两个远程用不同分支名，互不牵连；
- 哪个远程临时连不上，另一个照样能推。

缺点：

- 要敲两条命令，漏推是常态（推完 Gitee 忘了 GitHub）。

### 4.2 做法 B：一个 remote 配两个 push 地址

```powershell
git remote set-url --add --push origin https://gitee.com/moliangxx/jiangling.git
git remote set-url --add --push origin https://github.com/moliangxx/jiangling.git
git remote -v     # 应看到两行 (push)
```

一句话说明：从此 `git push origin main` 会**依次**往这两个地址推。

关键机制（最容易踩的坑）：

- 一旦设置了任何 pushurl，push 就**只走 pushurl 列表**，原来的 `url` 不再参与推送。所以两条 `--add` 都要执行；只加一条，就变成只推那一个地址，另一个被静默绕过。
- fetch 仍然用 `url`，所以"一个 remote 双地址"只解决推，不解决拉；`git pull origin main` 只会和 Gitee 对齐。

缺点（也是本仓库不用它的原因）：

- **失败提示很不明显**：推两个地址时，Git 按顺序执行，前一个成功后才会推后一个。后一个失败时命令以非零退出，但输出里只有一段 URL 报错，很容易被上一条的成功信息盖过去，结果就是"以为推完了，其实只推了一边"。前一个失败则会中断，后一个根本不执行。
- **rebase 冲突风险**：`pull --rebase` 只能对齐 fetch 那一个远程。如果两个远程的 main 已经分叉（本仓库 GitHub main 就是与本地无共同祖先的状态），为了让两边都能推而反复 rebase，会把同一批提交换成新 hash，两个远程的历史互不兼容，越对齐越乱。
- 排查困难：出问题时看不出是哪个地址、哪个 remote 的问题，日志里只有裸 URL。

结论：本仓库用做法 A。两边要求不同（Gitee `main`、GitHub `repo-restructure`），天然不适合合并成一个 remote。

---

## 5. 日常上传流程

```powershell
git pull --rebase origin main
git status --short
git add index/江灵通信协议/ JiangLing_ctrl/src/
git diff --cached --stat
git commit -m "feat: 超声测距接入 0x8C"
git push origin main
```

逐步说明：

1. **`git pull --rebase origin main`——为什么先拉**
   先把远程上别人（或另一台机器）的新提交垫到本地提交下面，让历史保持一条直线。不做这一步直接推，远程比你多提交时会以 `! [rejected] ... fetch first` 拒绝（§7.1）；用普通 `pull`（merge）又会多出一个"Merge branch 'main'"提交，本仓库历史一直是线性的，别破坏它。
2. **`git status --short`——先看清再动手**
   `M` 已改已跟踪、`D` 删除、`??` 未跟踪。这一步能发现意料之外的改动（比如 IDE 自动生成的配置）。
3. **`git add 指定目录`——为什么不用 `git add -A`**
   这个仓库把 App、固件、文档放在同一个工作区，`-A` 会把所有本地调试改动、临时脚本、还没写完的半成品一起提交。按目录（甚至按文件）加，天然形成"一次提交只做一件事"。
   PowerShell 里路径带中文或空格要加引号，例如 `git add "index/diagrams/主控-ESP32-S3.svg"`。
4. **`git diff --cached --stat`——提交前最后一眼**
   只列已暂存的文件和行数，防止又混进 `build/` 之类。
5. **`git commit -m "前缀: 中文摘要"`**
   本仓库沿用 `feat` / `fix` / `chore` / `docs` / `refactor` 前缀 + 一句中文说清"改了什么、为什么"。
6. **`git push origin main`**
   推 Gitee。需要同时更新 GitHub 时再补 `git push github main:repo-restructure`。

rebase 中途冲突：

```powershell
git status                 # 看哪些文件冲突
# 手动改完冲突文件后
git add 冲突文件
git rebase --continue
git rebase --abort         # 想放弃这次 rebase，回到操作前
```

---

## 6. 分支

### 6.1 新建并切换

```powershell
git switch -c feature/ultrasonic
```

一句话说明：`-c` 表示新建并切过去。老 Git 用 `git checkout -b feature/ultrasonic`，效果一样。

### 6.2 查看与切换

```powershell
git branch                 # 本地分支，* 是当前
git branch -r              # 远程跟踪分支
git switch main            # 切回 main
```

### 6.3 推送新分支

```powershell
git push -u origin feature/ultrasonic
git push -u github feature/ultrasonic
```

一句话说明：`-u` 把本地分支和远程分支绑定，之后在这个分支上直接 `git push` / `git pull` 即可，不用再写远程名和分支名。

### 6.4 删除分支

```powershell
git push origin --delete feature/ultrasonic   # 删远程
git branch -d feature/ultrasonic              # 删本地（未合并会拒绝，确需强删用 -D）
```

### 6.5 两个远程不同步怎么办

本仓库的现实情况：

| 远程 | 分支 | 状态 |
|---|---|---|
| Gitee（`origin`） | `main` | 与本地一致，日常主线 |
| GitHub（`github`） | `main` | 只有一个 `Initial commit`（`46830a9`），与本地无共同祖先，**不要直接推** |
| GitHub（`github`） | `repo-restructure` | 与本地 main 同步，承接所有推送 |

处理办法：

```powershell
git push github main:repo-restructure     # 继续推进 GitHub 的这个分支
git ls-remote github                      # 核对两边 commit 是否一致
```

等 GitHub 网页端把 `repo-restructure` 合并（或设为默认分支）之后，才考虑让本地直接推 GitHub `main`：

```powershell
git fetch github
git push github main                    # 合并后通常可快进；被拒就先 pull --rebase
```

任何时候都**不要**为了"推上去"而 force push GitHub `main`（§9）。

---

## 7. 踩过的报错

### 7.1 `! [rejected] ... (fetch first)` / `(non-fast-forward)`

- **现象**：`git push` 输出 `! [rejected] main -> main (fetch first)`，提示 `Updates were rejected because the remote contains work that you do not have locally`。
- **原因**：远程有你本地没有的提交（另一台机器推过、或网页端改过文件）。Git 不让你用旧历史覆盖新历史。
- **处理**：

```powershell
git pull --rebase origin main
git push origin main
```

冲突就按 §5 的 rebase 流程解决。绝对不要第一反应加 `--force`。

### 7.2 Gitee `hook declined`（邮箱隐私）

- **现象**：`remote: [rejected] ... hook declined`，或 Gitee 提示 "Push rejected because your email address ... is not allowed"，但 GitHub 同样的提交能推。
- **原因**：Gitee 账号开了"不公开我的邮箱地址"或提交邮箱不是账号绑定邮箱，服务端 hook 拒绝。
- **处理**：
  1. 核对提交里用的邮箱：`git log -1 --format=%ae`，与 `git config user.email` 对比；
  2. Gitee → 设置 → 邮箱管理，关闭邮箱隐私，或把 `user.email` 改成 Gitee 绑定邮箱；
  3. 已生成的提交要改作者再推：

```powershell
git commit --amend --reset-author --no-edit    # 只改最新一条
# 多条提交用交互式 rebase：git rebase -i HEAD~3 里把要改的标成 edit
git push origin main
```

### 7.3 `Recv failure: Connection was reset`

- **现象**：`fatal: unable to access 'https://github.com/...': Recv failure: Connection was reset`（Gitee 偶尔也会），常在推大仓库或网络波动时出现。
- **原因**：TLS 连接被中间网络掐断，不是仓库配置错误。GitHub 在国内尤其常见。
- **处理**（按顺序试）：

```powershell
git push origin main                    # 1. 原样重试一次，多数情况能过
git config --global http.postBuffer 524288000   # 2. 加大缓冲，缓解大包中断
git config --global --get http.proxy     # 3. 看有没有配错代理；有代理就确认代理在跑
git remote set-url github git@github.com:moliangxx/jiangling.git   # 4. 换 SSH（需先配好公钥）
```

> 提示：重试一次仍失败就该换手段或如实记录，不要反复重试同样的命令，也不要"顺手"改成 force。

### 7.4 远程历史与本地无共同祖先

- **现象**：`fatal: refusing to merge unrelated histories`；或 `git ls-remote github` 看到 GitHub `main` 是另一个 `Initial commit`，本地历史里根本没有它。
- **原因**：GitHub 仓库是网页端 "Initialize with README" 建的空壳，本地是从 App 仓库继承来的完整历史，两条线没有共同祖先。
- **处理**：先判断远端历史有没有价值。
  - **有价值** → 不要强推。用 `git pull github main --allow-unrelated-histories` 合并，或者干脆推到新分支再在网页端合并（本仓库当前就是这么做的：`repo-restructure`）。
  - **确认是空壳** → 才允许覆盖，而且必须先备份：

```powershell
git bundle create ..\jiangling_backup_20261113.bundle --all   # 整个仓库打包，出事先能救回来
git branch --show-current                                    # 确认站在 main 上
git push --force-with-lease github main                      # 带 lease 的 force，比裸 --force 安全
```

`--force-with-lease` 会在远程出现你没见过的提交时拒绝执行，避免覆盖别人的工作。

### 7.5 误把 `.idea`、`.kotlin`、`build/`、`*.log` 推上去

- **现象**：`git ls-files` 里出现 `JiangLing_app/.idea/...`、`.kotlin/...`、`build/...`、`build.log`，仓库体积暴涨，别人拉下来一堆本机文件。
- **原因**：`.gitignore` 写晚了，或者文件在规则生效前已经被 `git add` 跟踪（已跟踪的文件不受 `.gitignore` 约束）。
- **处理**：

```powershell
git ls-files | Select-String "\.idea|\.kotlin|build/|\.log$"   # 1. 先列出来
git rm -r --cached JiangLing_app/.idea JiangLing_app/.kotlin   # 2. 摘出索引，保留本地
git rm -r --cached "JiangLing_app/build"                       # 3. 编译目录同理（PowerShell 要引号）
git status --short                                             # 4. 确认只剩 D 状态
git commit -m "chore: 停止跟踪 IDE 与编译产物"
git push origin main
```

一句话说明：本仓库的 `3d7f8dc` 就是这么一次清理提交。

如果这些文件已经推了很久、需要从历史里彻底抹掉：

```powershell
pip install git-filter-repo
git filter-repo --path JiangLing_app/.idea --path JiangLing_app/.kotlin --invert-paths
```

这会重写所有 commit hash，两个远程都得 force 覆盖，必须先把两个远程都备份、并确认没有别人基于旧历史在工作。日常清理用 `git rm --cached` 就够了。

---

## 8. 常用查看命令

| 命令 | 一句话说明 |
|---|---|
| `git status --short` | 工作区/暂存区现状，`M` 改、`D` 删、`??` 未跟踪 |
| `git log --oneline -10` | 最近 10 条提交，一行一条 |
| `git log --oneline --graph --all` | 带分支图看全貌，确认历史是否线性 |
| `git ls-files` | 当前被跟踪的全部文件（判断脏文件就看它） |
| `git ls-files \| Measure-Object -Line` | PowerShell 里数跟踪文件条数 |
| `git diff` | 工作区相对暂存区的改动 |
| `git diff --cached` | 暂存区相对上次提交的改动（提交前必看） |
| `git diff --stat main origin/main` | 本地和 Gitee main 的差异概览 |
| `git remote -v` | 远程名与地址，看 `(push)` 有几行 |
| `git ls-remote origin main` | 不下载任何东西，直接问远程 main 指向哪个 commit |
| `git show --stat HEAD` | 看最近一次提交都改了什么 |
| `git branch -vv` | 本地分支、当前提交、跟踪关系 |

---

## 9. 安全约定

1. **force push 之前先备份**：`git bundle create ..\jiangling_backup_日期.bundle --all`，一行命令保住全部分支和标签。
2. **force 前确认三件事**：当前分支（`git branch --show-current`）、目标分支（命令里写全 `远程 本地:远程`）、远端有没有别人的提交（`git ls-remote`、`git fetch` 后再看）。
3. **用 `--force-with-lease`，不用裸 `--force`**：前者在远端有新提交时会拒绝。
4. **永远不推**：`local.properties`（本机 SDK 路径）、`*.jks` / `*.keystore`（签名密钥）、`.env` / token / 密码。这些一旦进了历史，删文件也没用，得重写历史。
5. **提交前 `git diff --cached --stat` 复核**；不要 `git add -A`，尤其在这个 App + 固件 + 文档混放的工作区。
6. **两个远程都推完再收工**：推完 Gitee 用 `git ls-remote origin main`、推完 GitHub 用 `git ls-remote github` 各核对一次 commit hash。
7. **GitHub 的 `main` 不要动**：当前它以 `repo-restructure` 分支接收内容，合并动作在网页端做。
