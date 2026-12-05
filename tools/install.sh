#!/usr/bin/env bash
# install.sh — MouseKeyControl (Linux) 安装 / 卸载 / 图标维护（单文件）
#
# 用法：
#   tools/install.sh             安装（构建 + 二进制 + 图标 + 自启动 + 权限）
#   tools/install.sh icons [目录] 仅生成主题图标（默认 ~/.local/share/icons/hicolor）
#   tools/install.sh uninstall   卸载
#   tools/install.sh pack        生成自包含安装包（新电脑只需拷这一个文件）
#
# 安装内容：/usr/local/bin/mousekeycontrold（sudo）、图标、自启动、
#           udev 规则与用户组（仅当 /dev/uinput 不可写时，需重新登录生效）
set -euo pipefail
cd "$(dirname "$0")/.."

BIN_NAME=mousekeycontrold
PREFIX=/usr/local
ICON_OUT=${2:-$HOME/.local/share/icons/hicolor}
MKC_VERSION=2.3

# ---------- 图标（从 assets 生成多尺寸主题图标，名称与托盘代码一致） ----------

do_icons() {
    local out=$ICON_OUT
    local SRC=assets
    declare -A MAP=(
        [mouse_icon_256.png]=mousekeycontrol-normal
        [mouse_icon_pressed_256.png]=mousekeycontrol-pressed
        [mouse_icon_disabled_256.png]=mousekeycontrol-disabled
    )
    install_at_size() {
        local size=$1 png=$2 name=$3 dir="$out/${size}x${size}/apps"
        mkdir -p "$dir"
        if command -v convert >/dev/null 2>&1 && [ "$size" != 256 ]; then
            convert "$SRC/$png" -resize "${size}x${size}" "$dir/$name.png"
        else
            cp "$SRC/$png" "$dir/$name.png"
        fi
    }
    for png in "${!MAP[@]}"; do
        local name=${MAP[$png]}
        [ -f "$SRC/$png" ] || { echo "缺图标源文件：$SRC/$png"; exit 1; }
        for size in 256 128 64 48 32 16; do
            install_at_size "$size" "$png" "$name"
        done
        echo "已安装：$name（多尺寸）"
    done
    command -v gtk-update-icon-cache >/dev/null 2>&1 &&
        gtk-update-icon-cache -f -t "$out" 2>/dev/null || true
    echo "图标完成：$out"
}

# ---------- 安装 ----------

do_install() {
    echo "== 构建 =="
    make -j"$(nproc)" >/dev/null
    echo "构建完成：bin/$BIN_NAME"

    echo "== 停止运行中的旧实例 =="
    # comm 字段被内核截到 15 字符，按名字精确匹配会失败，必须用 -f
    pkill -f '(^|/)mousekeycontrold( |$)' 2>/dev/null && sleep 1 || true

    echo "== 安装二进制 =="
    if [ ! -w "$PREFIX/bin" ]; then SUDO=sudo; else SUDO=""; fi
    $SUDO install -m 0755 "bin/$BIN_NAME" "$PREFIX/bin/$BIN_NAME"
    echo "已安装：$PREFIX/bin/$BIN_NAME"

    echo "== 安装图标 =="
    do_icons

    echo "== 安装启动器条目 =="
    mkdir -p ~/.local/share/applications
    cat > ~/.local/share/applications/mousekeycontrol.desktop <<'LAUNCHER'
[Desktop Entry]
Type=Application
Name=鼠标键
Comment=用数字小键盘控制鼠标（点击启动后台服务与托盘图标）
Exec=systemctl --user start mousekeycontrol.service
Icon=mousekeycontrol-normal
Terminal=false
Categories=Utility;
LAUNCHER
    update-desktop-database ~/.local/share/applications 2>/dev/null || true

    echo "== systemd 用户服务（含看门狗：进程冻结自动恢复）=="
    mkdir -p ~/.config/systemd/user
    cat > ~/.config/systemd/user/mousekeycontrol.service <<UNIT
[Unit]
Description=MouseKeyControl (鼠标键)
After=default.target

[Service]
Type=notify
NotifyAccess=main
ExecStart=$PREFIX/bin/$BIN_NAME
Restart=on-failure
RestartSec=3
WatchdogSec=30

[Install]
WantedBy=default.target
UNIT
    if command -v systemctl >/dev/null 2>&1 &&
       systemctl --user daemon-reload 2>/dev/null &&
       systemctl --user enable --now mousekeycontrol.service 2>/dev/null; then
        rm -f ~/.config/autostart/mousekeycontrol.desktop
    rm -f ~/.local/share/applications/mousekeycontrol.desktop   # 旧自启动退役，避免双实例
        echo "已启用 systemd 用户服务（Restart=on-failure + WatchdogSec=30）"
        STARTED=1
    else
        echo "systemctl --user 不可用，回退为自启动文件"
        mkdir -p ~/.config/autostart
        cat > ~/.config/autostart/mousekeycontrol.desktop <<DESK
[Desktop Entry]
Type=Application
Name=鼠标键
Comment=用数字小键盘控制鼠标（关闭 Num Lock 生效）
Exec=$PREFIX/bin/$BIN_NAME
Terminal=false
X-GNOME-Autostart-enabled=true
DESK
    fi

    echo "== 输入设备权限 =="
    if [ -w /dev/uinput ]; then
        echo "/dev/uinput 可写 ✓（用户已在 uinput 组）"
    else
        echo "/dev/uinput 不可写，配置 udev 规则与用户组（需要 sudo）…"
        $SUDO sh -c 'cat > /etc/udev/rules.d/79-mousekeycontrol.rules' <<'RULE'
# MouseKeyControl：允许 mousekeycontrol 组使用 uinput
KERNEL=="uinput", GROUP="mousekeycontrol", MODE="0660"
RULE
        getent group mousekeycontrol >/dev/null || $SUDO groupadd -r mousekeycontrol
        $SUDO gpasswd -a "$USER" mousekeycontrol
        # input 组：读取热插入的键盘设备（现有的座席设备走 logind ACL 即可读）
        $SUDO gpasswd -a "$USER" input 2>/dev/null || true
        $SUDO udevadm control --reload-rules
        $SUDO udevadm trigger /dev/uinput 2>/dev/null || true
        echo "已添加 udev 规则并把 $USER 加入 mousekeycontrol / input 组。"
        echo "⚠️ 组权限要重新登录才生效，请注销后重新登录，再启动程序。"
    fi

    echo "== RCU 调优（缓解设备操作偶发长等待）=="
    if [ ! -w /sys/kernel/rcu_expedited ]; then SUDO2=sudo; else SUDO2=""; fi
    echo 1 2>/dev/null | \$SUDO2 tee /sys/kernel/rcu_expedited >/dev/null 2>&1 || true
    echo 1 | tee /sys/kernel/rcu_expedited >/dev/null 2>&1 || true
    echo "w! /sys/kernel/rcu_expedited - - - - 1" > /etc/tmpfiles.d/mousekeycontrol-rcu.conf 2>/dev/null \
        || echo "w! /sys/kernel/rcu_expedited - - - - 1" | \$SUDO2 tee /etc/tmpfiles.d/mousekeycontrol-rcu.conf >/dev/null 2>&1 || true

    echo
    echo "== 完成 =="
    if [ "${STARTED:-0}" = 1 ]; then
        echo "服务已启动（systemctl --user status mousekeycontrol 可查看）。"
    else
        echo "启动方式：登录后自动启动，或手动运行 $PREFIX/bin/$BIN_NAME"
        read -r -p "现在就启动？（y/N）" ans || ans=""
        if [ "${ans:-n}" = y ] || [ "${ans:-n}" = Y ]; then
            setsid -f "$PREFIX/bin/$BIN_NAME" >/dev/null 2>&1
            sleep 1
            pgrep -f "(^|/)$BIN_NAME( |\$)" >/dev/null && echo "已启动，托盘应出现图标。" \
                || echo "启动失败，请手动运行查看输出。"
        fi
    fi
}

# ---------- 卸载 ----------

do_uninstall() {
    echo "== 停止 systemd 用户服务 =="
    systemctl --user disable --now mousekeycontrol.service 2>/dev/null || true
    rm -f ~/.config/systemd/user/mousekeycontrol.service
    systemctl --user daemon-reload 2>/dev/null || true

    echo "== 停止运行中的实例 =="
    pkill -f '(^|/)mousekeycontrold( |$)' 2>/dev/null && sleep 1 || true

    echo "== 删除文件 =="
    if [ ! -w "$PREFIX/bin" ]; then SUDO=sudo; else SUDO=""; fi
    $SUDO rm -f "$PREFIX/bin/$BIN_NAME"
    rm -f ~/.config/autostart/mousekeycontrol.desktop
    rm -f ~/.local/share/applications/mousekeycontrol.desktop
    rm -rf ~/.local/share/icons/hicolor/*/apps/mousekeycontrol*.png
    command -v gtk-update-icon-cache >/dev/null 2>&1 &&
        gtk-update-icon-cache -f -t ~/.local/share/icons/hicolor 2>/dev/null || true

    echo "== 移除 udev 规则（需 sudo）=="
    if [ -w /etc/udev/rules.d ]; then SUDO=""; else SUDO=sudo; fi
    $SUDO rm -f /etc/udev/rules.d/79-mousekeycontrol.rules
    $SUDO udevadm control --reload-rules 2>/dev/null || true

    echo "配置与日志保留在 ~/.config/mousekeycontrol/（如不需要请手动删除）。"
    echo "卸载完成。"
}

# ---------- 打包：生成自包含安装包（新机器无需源码/编译环境） ----------

b64_payload() {  # $1=文件 → gzip+base64 单行
    gzip -9 -c "$1" | base64 -w0
}

do_pack() {
    echo "== 构建 =="
    make -j"$(nproc)" >/dev/null
    [ -f "bin/$BIN_NAME" ] || { echo "构建失败"; exit 1; }
    [ -f assets/mouse_icon_256.png ] || { echo "缺图标素材"; exit 1; }

    echo "== 生成自包含安装包 =="
    local OUT=mousekeycontrol-installer.sh
    local B_BIN B_N P_P P_D
    B_BIN=$(b64_payload "bin/$BIN_NAME")
    P_N=$(b64_payload assets/mouse_icon_256.png)
    P_P=$(b64_payload assets/mouse_icon_pressed_256.png)
    P_D=$(b64_payload assets/mouse_icon_disabled_256.png)

    cat > "$OUT" <<HEADER
#!/usr/bin/env bash
# 鼠标键 (MouseKeyControl) 自包含安装包 v$MKC_VERSION
# 内含预编译二进制（x86_64）与图标 —— 新电脑无需源码和编译环境
#
# 用法：
#   bash $OUT            安装（/usr/local/bin + 图标 + 自启动 + 权限）
#   bash $OUT uninstall  卸载
#
# 可用环境变量覆盖安装位置：PREFIX=~/\.local HOME=... bash $OUT
set -euo pipefail
MKC_VERSION="$MKC_VERSION"
PREFIX=\${PREFIX:-/usr/local}
SUDO=""
BIN="\$PREFIX/bin/mousekeycontrold"
ICONS=\$HOME/.local/share/icons/hicolor
AUTO=\$HOME/.config/autostart/mousekeycontrol.desktop

B_BIN='$B_BIN'
P_N='$P_N'
P_P='$P_P'
P_D='$P_D'

extract() {  # \$1=目标 \$2=payload
    printf '%s' "\$2" | base64 -d | gzip -d > "\$1"
}

stop_old() {
    pkill -f '(^|/)mousekeycontrold( |\$)' 2>/dev/null && sleep 1 || true
}

do_uninstall() {
    stop_old
    if [ ! -w "\$PREFIX/bin" ]; then SUDO=sudo; else SUDO=""; fi
    \$SUDO rm -f "\$BIN"
    rm -f "\$AUTO"
    rm -rf \$ICONS/*/apps/mousekeycontrol*.png
    if [ -w /etc/udev/rules.d ]; then SUDO=""; else SUDO=sudo; fi
    \$SUDO rm -f /etc/udev/rules.d/79-mousekeycontrol.rules
    \$SUDO udevadm control --reload-rules 2>/dev/null || true
    echo "配置与日志保留在 ~/.config/mousekeycontrol/。卸载完成。"
}

do_install() {
    echo "== 鼠标键 MouseKeyControl v\$MKC_VERSION 安装 =="
    stop_old

    echo "== 安装二进制 =="
    mkdir -p "\$PREFIX/bin" 2>/dev/null || \$SUDO mkdir -p "\$PREFIX/bin" || true
    # 先提取到 /tmp，再移动到位（目标目录不可写时用 sudo mv）
    extract /tmp/.mkc-bin "\$B_BIN"
    if mv /tmp/.mkc-bin "\$BIN" 2>/dev/null; then
        chmod 0755 "\$BIN" 2>/dev/null || true
    else
        SUDO=sudo
        \$SUDO mv /tmp/.mkc-bin "\$BIN" || { rm -f /tmp/.mkc-bin; echo "安装失败：无法写入 \$BIN（sudo 密码输入了吗？）"; exit 1; }
        \$SUDO chmod 0755 "\$BIN"
    fi
    rm -f /tmp/.mkc-bin
    [ -x "\$BIN" ] || { echo "安装失败：\$BIN 不存在"; exit 1; }
    echo "已安装：\$BIN"

    echo "== 安装图标 =="
    for size in 256 128 64 48 32 16; do mkdir -p "\$ICONS/\${size}x\${size}/apps"; done
    extract "\$ICONS/256x256/apps/mousekeycontrol-normal.png" "\$P_N"
    extract "\$ICONS/256x256/apps/mousekeycontrol-pressed.png" "\$P_P"
    extract "\$ICONS/256x256/apps/mousekeycontrol-disabled.png" "\$P_D"
    for size in 128 64 48 32 16; do
        cp "\$ICONS/256x256/apps/mousekeycontrol-normal.png" "\$ICONS/\${size}x\${size}/apps/" 2>/dev/null
        cp "\$ICONS/256x256/apps/mousekeycontrol-pressed.png" "\$ICONS/\${size}x\${size}/apps/" 2>/dev/null
        cp "\$ICONS/256x256/apps/mousekeycontrol-disabled.png" "\$ICONS/\${size}x\${size}/apps/" 2>/dev/null
    done
    command -v gtk-update-icon-cache >/dev/null 2>&1 &&
        gtk-update-icon-cache -f -t "\$ICONS" 2>/dev/null || true

    echo "== systemd 用户服务（含看门狗自动恢复）=="
    mkdir -p "\$HOME/.config/systemd/user"
    cat > "\$HOME/.config/systemd/user/mousekeycontrol.service" <<UNIT
[Unit]
Description=MouseKeyControl (鼠标键)
After=default.target

[Service]
Type=notify
NotifyAccess=main
ExecStart=\$BIN
Restart=on-failure
RestartSec=3
WatchdogSec=30

[Install]
WantedBy=default.target
UNIT
    if command -v systemctl >/dev/null 2>&1 &&
       systemctl --user daemon-reload 2>/dev/null &&
       systemctl --user enable --now mousekeycontrol.service 2>/dev/null; then
        rm -f "\$HOME/.config/autostart/mousekeycontrol.desktop"
        echo "已启用 systemd 用户服务（WatchdogSec=30）"
    fi
    # RCU 调优（尽力执行）
    if [ -w /sys/kernel/rcu_expedited ]; then
        echo 1 > /sys/kernel/rcu_expedited 2>/dev/null || true
    fi

    echo "== 输入设备权限 =="
    if [ -w /dev/uinput ]; then
        echo "/dev/uinput 可写 ✓"
    else
        echo "/dev/uinput 不可写：需要配置 udev 规则与用户组（需要 sudo）…"
        if [ -w /etc/udev/rules.d ]; then SUDO=""; else SUDO=sudo; fi
        \$SUDO sh -c 'cat > /etc/udev/rules.d/79-mousekeycontrol.rules' <<'RULE'
# MouseKeyControl：允许 mousekeycontrol 组使用 uinput
KERNEL=="uinput", GROUP="mousekeycontrol", MODE="0660"
RULE
        getent group mousekeycontrol >/dev/null || \$SUDO groupadd -r mousekeycontrol
        \$SUDO gpasswd -a "\$USER" mousekeycontrol
        \$SUDO gpasswd -a "\$USER" input 2>/dev/null || true
        \$SUDO udevadm control --reload-rules
        echo "⚠️ 组权限要重新登录才生效，请注销后重新登录。"
    fi

    echo
    echo "== 完成 =="
    read -r -p "现在就启动？（y/N）" ans
    if [ "\${ans:-n}" = y ] || [ "\${ans:-n}" = Y ]; then
        setsid -f "\$BIN" >/dev/null 2>&1
        sleep 1
        pgrep -f "(^|/)mousekeycontrold( |\$)" >/dev/null && echo "已启动，托盘应出现图标。" \
            || echo "启动失败，请手动运行 \$BIN 查看。"
    fi
}

case "\${1:-install}" in
    install)   do_install ;;
    uninstall) do_uninstall ;;
    *)
        echo "用法：bash \$0 [install|uninstall]"
        ;;
esac
HEADER
    chmod +x "$OUT"
    echo "已生成：$PWD/$OUT（复制到新电脑后 bash 执行即可）"
}

# ---------- 打包：deb 安装包（新电脑双击即可图形化安装/卸载） ----------

do_pack_deb() {
    echo "== 构建 =="
    make -j"$(nproc)" >/dev/null
    [ -f "bin/$BIN_NAME" ] || { echo "构建失败"; exit 1; }

    local STAGE=/tmp/mkc-deb-stage
    rm -rf "$STAGE"
    echo "== 组装 deb =="
    mkdir -p "$STAGE/DEBIAN" \
             "$STAGE/usr/bin" \
             "$STAGE/usr/lib/systemd/user" \
             "$STAGE/usr/share/icons/hicolor/256x256/apps" \
             "$STAGE/usr/share/applications" \
             "$STAGE/usr/share/doc/mousekeycontrol"

    cp "bin/$BIN_NAME" "$STAGE/usr/bin/"

    cat > "$STAGE/usr/lib/systemd/user/mousekeycontrol.service" <<UNIT
[Unit]
Description=MouseKeyControl (鼠标键)
After=default.target

[Service]
Type=notify
NotifyAccess=main
ExecStart=/usr/bin/mousekeycontrold
Restart=on-failure
RestartSec=3
WatchdogSec=30

[Install]
WantedBy=default.target
UNIT

    cp assets/mouse_icon_256.png        "$STAGE/usr/share/icons/hicolor/256x256/apps/mousekeycontrol-normal.png"
    cp assets/mouse_icon_pressed_256.png  "$STAGE/usr/share/icons/hicolor/256x256/apps/mousekeycontrol-pressed.png"
    cp assets/mouse_icon_disabled_256.png "$STAGE/usr/share/icons/hicolor/256x256/apps/mousekeycontrol-disabled.png"

    cat > "$STAGE/usr/share/applications/mousekeycontrol.desktop" <<'LAUNCHER'
[Desktop Entry]
Type=Application
Name=鼠标键
Comment=用数字小键盘控制鼠标（点击启动后台服务与托盘图标）
Exec=systemctl --user start mousekeycontrol.service
Icon=mousekeycontrol-normal
Terminal=false
Categories=Utility;
StartupNotify=true
LAUNCHER
    [ -f README.md ] && cp README.md "$STAGE/usr/share/doc/mousekeycontrol/"
    [ -f LICENSE ] && cp LICENSE "$STAGE/usr/share/doc/mousekeycontrol/"

    cat > "$STAGE/DEBIAN/control" <<CTRL
Package: mousekeycontrol
Version: 2.3
Section: utils
Priority: optional
Architecture: amd64
Maintainer: ri712 <ri712@noreply.gitee.com>
Depends: libc6 (>= 2.34), libsystemd0, libx11-6
Description: 鼠标键 — 用数字小键盘控制鼠标
 关闭 Num Lock（灯灭）后小键盘变为鼠标：移动、单击、拖拽、滚轮；
 打开 Num Lock（灯亮）立即还原数字输入，两种模式一键切换。
 内置 systemd 看门狗，进程异常自动恢复。
CTRL

    cat > "$STAGE/DEBIAN/postinst" <<'POST'
#!/bin/sh
set -e
# udev 规则：mousekeycontrol 组可写 uinput
cat > /etc/udev/rules.d/79-mousekeycontrol.rules <<'RULE'
# MouseKeyControl：允许 mousekeycontrol 组使用 uinput
KERNEL=="uinput", GROUP="mousekeycontrol", MODE="0660"
RULE
udevadm control --reload-rules 2>/dev/null || true
udevadm trigger /dev/uinput 2>/dev/null || true

# 把真实桌面用户加入组（uid>=1000 且有 shell 的用户）
getent group mousekeycontrol >/dev/null || groupadd -r mousekeycontrol
for u in $(awk -F: '$3 >= 1000 && $7 !~ /nologin|false/ {print $1}' /etc/passwd); do
    gpasswd -a "$u" mousekeycontrol >/dev/null 2>&1 || true
    gpasswd -a "$u" input >/dev/null 2>&1 || true
done

# RCU 调优： Expedited 宽限期（缓解设备操作偶发长等待）
echo "w! /sys/kernel/rcu_expedited - - - - 1" > /etc/tmpfiles.d/mousekeycontrol-rcu.conf
systemd-tmpfiles --create /etc/tmpfiles.d/mousekeycontrol-rcu.conf 2>/dev/null || true

# 为所有用户会话启用 systemd 用户服务（含看门狗自动恢复）
systemctl --global enable mousekeycontrol.service 2>/dev/null || true

# 旧版/旧路径清理
rm -f /usr/local/bin/mousekeycontrold 2>/dev/null || true
rm -f /home/*/.config/autostart/mousekeycontrol.desktop 2>/dev/null || true
rm -rf /home/*/.local/share/icons/hicolor/*/apps/mousekeycontrol*.png 2>/dev/null || true

# 清理源码安装残留的用户级 unit（会遮蔽 deb 的正式 unit）
rm -f /home/*/.config/systemd/user/mousekeycontrol.service 2>/dev/null || true

# 已登录的桌面用户：立即重载并重启服务（无需重新登录）。
# root → 用户 用 su（runuser 的 #uid 写法在部分环境不可用）
for ud in /run/user/*; do
    uid=${ud#/run/user/}
    case "$uid" in ''|*[!0-9]*) continue;; esac
    u_name=$(getent passwd "$uid" | cut -d: -f1)
    [ -n "$u_name" ] || continue
    su -s /bin/sh "$u_name" -c \
        "XDG_RUNTIME_DIR=/run/user/$uid systemctl --user daemon-reload; \
         XDG_RUNTIME_DIR=/run/user/$uid systemctl --user restart mousekeycontrol.service" \
        >/dev/null 2>&1 || true
done
exit 0
POST

    cat > "$STAGE/DEBIAN/prerm" <<'PRE'
#!/bin/sh
set -e
systemctl --global disable mousekeycontrol.service 2>/dev/null || true
pkill -f '(^|/)mousekeycontrold( |$)' 2>/dev/null || true
exit 0
PRE

    chmod 0755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/prerm" "$STAGE/usr/bin/$BIN_NAME"
    find "$STAGE" -type d -exec chmod 0755 {} \;
    find "$STAGE" -type f -exec chmod 0644 {} \;
    chmod 0755 "$STAGE/usr/bin/$BIN_NAME" "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/prerm"

    dpkg-deb --build --root-owner-group "$STAGE" mousekeycontrol_2.3_amd64.deb
    rm -rf "$STAGE"
    echo "已生成：$PWD/mousekeycontrol_2.3_amd64.deb"
    echo "新电脑安装：双击该文件（软件包安装器）→ 安装 → 注销重登即可。"
}

# ---------- 入口 ----------# ---------- 入口 ----------

case "${1:-install}" in
    install)   do_install ;;
    icons)     do_icons ;;
    uninstall) do_uninstall ;;
    pack)      do_pack ;;
    pack-deb)  do_pack_deb ;;
    *)
        echo "用法：tools/install.sh [install|icons|uninstall]"
        exit 1
        ;;
esac
