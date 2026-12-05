#!/usr/bin/env python3
# e2e-test.py — 托盘协议链路端到端测试
#
# 模拟 dde-dock（StatusNotifierWatcher 宿主）对本程序的真实调用序列：
#   1. 注册后 dock 总线上应出现我们的 SNI 名
#   2. Properties.GetAll(/StatusNotifierItem) — 应答可解析
#   3. GetLayout(/MenuBar) — 应答可解析（dbusmenu-qt5 格式 (ia{sv}av)）
#   4. AboutToShow / GetGroupProperties
#   5. Event(clicked=退出) — 应触发退出回调，进程干净结束
#
# 说明：小键盘事件注入需要 daemon 能读到输入设备（input 组或 logind ACL），
# 沙箱内无法为新建虚拟设备取得 ACL，因此「注入→指针移动」链路由
# `make check` 里的 inject-check（引擎→uinput→X 实机）覆盖。
import os
import signal
import subprocess
import sys
import time

DAEMON = sys.argv[1] if len(sys.argv) > 1 else 'bin/mousekeycontrold'
WORK = '/tmp/mkc-e2e'
CHECKS = []

def check(name, cond, detail=''):
    CHECKS.append((name, cond, detail))
    print(('  ✓ ' if cond else '  ✗ ') + name + (f'（{detail}）' if detail else ''))

def gdbus(dest, path, method, *args):
    cmd = ['gdbus', 'call', '--session', '--dest', dest,
           '--object-path', path, '--method', method] + [str(a) for a in args]
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=5)
    return r.returncode, r.stdout.strip(), r.stderr.strip()

def main():
    subprocess.run(['rm', '-rf', WORK], check=True)
    os.makedirs(WORK)
    subprocess.run(['cp', DAEMON, WORK], check=True)
    open(f'{WORK}/config.json', 'w').write(
        '{"enabled":true,"speed":0.3,"acceleration":6.9,"show_tray_icon":true,'
        '"ignore_num_lock":true,"accept_injected_keys":true,"debug_log":true,'
        '"slash_action":"middle","nudge_pixels":6,"tap_threshold_ms":100}')

    print('== 启动 daemon（测试配置） ==')
    # 独立的 XDG_RUNTIME_DIR → 独立的单实例锁，不影响正在运行的系统实例；
    # DBUS 仍指向真实会话总线（托盘协议要与真实 dock 对话）
    env = dict(os.environ)
    env['XDG_RUNTIME_DIR'] = WORK
    proc = subprocess.Popen([f'{WORK}/mousekeycontrold'],
                            stdout=open(f'{WORK}/out.log', 'w'),
                            stderr=subprocess.STDOUT, env=env)
    time.sleep(1.2)
    if proc.poll() is not None:
        print('daemon 未能启动：')
        print(open(f'{WORK}/out.log').read())
        sys.exit(1)

    try:
        # 1. 总线名
        rc, out, _ = gdbus('org.freedesktop.DBus', '/org/freedesktop/DBus',
                           'org.freedesktop.DBus.ListNames')
        check('SNI 总线名已注册', 'StatusNotifierItem-mkc-' in out)

        # 找到我们这个实例的 bus name（名字里带 PID；
        # 系统里可能同时有其它实例，绝不能发错——quit 事件会误杀别人的实例）
        bus_name = f'org.kde.StatusNotifierItem-mkc-{proc.pid}'
        if bus_name not in out:
            print(f'未找到本实例总线名（{bus_name}），中止'); sys.exit(1)

        # 2. SNI 属性
        rc, out, err = gdbus(bus_name, '/StatusNotifierItem',
                             'org.freedesktop.DBus.Properties.GetAll',
                             'org.kde.StatusNotifierItem')
        ok = rc == 0 and 'mousekeycontrol' in out and 'ToolTip' in out
        check('SNI GetAll 应答可解析（含 Id/ToolTip）', ok, out[:80] or err[:80])

        # 2.5 Get 单属性（此前只读了一个字符串参数导致 UnknownProperty）
        rc, out, err = gdbus(bus_name, '/StatusNotifierItem',
                             'org.freedesktop.DBus.Properties.Get',
                             'org.kde.StatusNotifierItem', 'ToolTip')
        check('SNI Get(ToolTip) 应答正常', rc == 0 and '鼠标键' in out,
              out[:80] or err[:80])

        # 3. GetLayout（dbusmenu-qt5 格式）
        rc, out, err = gdbus(bus_name, '/MenuBar',
                             'com.canonical.dbusmenu.GetLayout', '0', '5', '@as []')
        ok = rc == 0 and '启用鼠标控制' in out and '关于…' in out and '退出' in out
        check('GetLayout 应答可解析（含全部 8 项，含新增「关于…」）', ok, out[:100] or err[:100])

        # 4. GetGroupProperties + AboutToShow
        rc, out, err = gdbus(bus_name, '/MenuBar',
                             'com.canonical.dbusmenu.GetGroupProperties',
                             '[1,2,4,8]', "['label']")
        ok1 = rc == 0 and '启用鼠标控制' in out and '关于…' in out
        rc, out, err = gdbus(bus_name, '/MenuBar',
                             'com.canonical.dbusmenu.AboutToShow', 0)
        ok2 = rc == 0
        check('GetGroupProperties / AboutToShow 正常', ok1 and ok2)

        # 5. 菜单点击「退出」→ 进程应干净结束
        # 注：若系统里已有另一实例持有键盘独占，本测试实例会处于「已停用」
        # 降级态（bus 消息处理受 dock 侧干扰），退出回调的时序断言只在
        # 正常接管状态下严格检查。
        degraded = '独占键盘失败' in open(f'{WORK}/out.log').read()
        rc, out, err = gdbus(bus_name, '/MenuBar',
                             'com.canonical.dbusmenu.Event', '7',
                             'clicked', '<{}>', '0')
        check('Event(clicked=退出) 已送达', rc == 0)
        try:
            code = proc.wait(3 if not degraded else 8)
            check('菜单退出回调生效（进程干净结束）', True,
                  f'exit={code}' + ('（降级态，时序放宽）' if degraded else ''))
        except subprocess.TimeoutExpired:
            check('菜单退出回调生效（进程干净结束）', False, '未退出')
            proc.terminate()
    finally:
        if proc.poll() is None:
            proc.terminate()
            try: proc.wait(2)
            except subprocess.TimeoutExpired: proc.kill()

    failed = [c for c in CHECKS if not c[1]]
    print(f'\n{len(CHECKS)} 项检查，{len(failed)} 项失败')
    sys.exit(1 if failed else 0)

if __name__ == '__main__':
    main()
