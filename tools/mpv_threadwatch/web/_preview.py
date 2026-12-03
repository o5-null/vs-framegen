"""开发用预览：把 web/ 下的模块按 MANIFEST 拼起来，配一份假数据生成单文件 HTML。

    python tools/mpv_threadwatch/web/_preview.py            # -> out/preview.html
    python tools/mpv_threadwatch/web/_preview.py --hover lane

生成物是一个完全自包含的静态页（file:// 双击就能开），用来肉眼验收和截图；
不参与生产路径 —— 生产路径由 render_html.timeline_source() 读 web/inline.py，
这里只是同一套拼接逻辑的开发版（外加几个模拟交互的参数）。

预览页支持的 URL 参数（截图时用，用来固定住 hover / 拖拽这类瞬态）：
    ?hover=lane|metric|thread|mark   模拟一次鼠标移到某行/某个标记上
    ?drag=group|<组键>               模拟"按住组头往下拖"，停在拖动中的状态
    ?collapsed=vfg,vsr               进页面就折叠这些组
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))         # ...\tools\mpv_threadwatch\web
ROOT = os.path.dirname(HERE)                              # ...\tools\mpv_threadwatch
if ROOT not in sys.path:
    sys.path.insert(0, ROOT)

import render_html                                        # noqa: E402
import _smoke_lanes                                       # noqa: E402

MANIFEST = os.path.join(HERE, "MANIFEST")


# ---------------------------------------------------------------- 拼接

def manifest_files():
    """读 MANIFEST：每行一个文件名，空行和 # 注释忽略，entry 必须在最后。"""
    names = []
    with open(MANIFEST, encoding="utf-8") as f:
        for line in f:
            name = line.strip()
            if not name or name.startswith("#"):
                continue
            names.append(name)
    if not names or names[-1] != "entry.js":
        raise SystemExit("MANIFEST 的最后一行必须是 entry.js")
    return names


def scripts():
    """按 MANIFEST 顺序拼接全部模块源码，返回可直接内联的 JS 文本。"""
    parts = []
    for name in manifest_files():
        path = os.path.join(HERE, name)
        if not os.path.exists(path):
            raise SystemExit("MANIFEST 里列了不存在的文件: " + name)
        with open(path, encoding="utf-8") as f:
            src = f.read()
        parts.append("/* ---- %s ---- */\n%s" % (name, src.rstrip()))
    return "\n".join(parts) + "\n"


# ---------------------------------------------------------------- 假数据

def demo_summary():
    """在 _smoke_lanes 的基础上补几个组的打点，好让八个分组都露脸。"""
    s = _smoke_lanes.fake_summary()
    lanes = s["trace"]["lanes"]

    # 编解码组：每帧一条 decode
    lanes.append({
        "name": "decode", "cat": "mpv", "count": 300, "median_ms": 4.2,
        "instant": False,
        "events": [{"t_ms": k * 33.3 + 1.0, "dur_ms": 4.2} for k in range(300)],
    })
    # VS 脚本组：隔帧一次
    lanes.append({
        "name": "vpy_frame", "cat": "vpy", "count": 150, "median_ms": 6.8,
        "instant": False,
        "events": [{"t_ms": k * 66.6 + 5.0, "dur_ms": 6.8} for k in range(150)],
    })
    # 超分组：跟在帧生成后面
    lanes.append({
        "name": "sr", "cat": "sr", "count": 150, "median_ms": 3.4,
        "instant": False,
        "events": [{"t_ms": k * 66.6 + 26.0, "dur_ms": 3.4} for k in range(150)],
    })
    # 去重判定：跟 cut 一起放标记带，验证两种颜色都能显示
    lanes.append({
        "name": "dup", "cat": "vfg", "count": 12, "median_ms": 0.0,
        "instant": True,
        "events": [{"t_ms": k * 833.0 + 20.0, "dur_ms": 0,
                    "args": {"n": k * 25, "block_max": 0.0021}} for k in range(12)],
    })
    return s


# ---------------------------------------------------------------- 演示脚本

DEMO_JS = r"""
/* ---- 预览页演示：用真实鼠标事件钉住 hover / 拖拽状态，方便截图 ---- */
(function () {
  var q = new URLSearchParams(location.search);
  var cv = document.getElementById('cv');

  // 预览页出错时别静默：把信息挂到 <body data-demo-error>，--dump-dom 能看见
  window.addEventListener('error', function (e) {
    document.body.setAttribute('data-demo-error',
      (e.message || '') + ' @' + (e.filename || '') + ':' + (e.lineno || ''));
  });
  document.body.setAttribute('data-demo', location.search || '(none)');

  function fire(type, x, y, target) {
    var r = cv.getBoundingClientRect();
    (target || window).dispatchEvent(new MouseEvent(type, {
      clientX: r.left + x, clientY: r.top + y,
      bubbles: true, cancelable: true, button: 0,
    }));
  }

  var collapsed = q.get('collapsed');
  if (collapsed) {
    collapsed.split(',').forEach(function (n) { TW.S.collapsed.add(n.trim()); });
    TW.resize();
  }

  function rows(kind, name) {
    var out = [];
    TW.layout().forEach(function (g) {
      g.rows.forEach(function (it) {
        if (it.kind === kind && (!name || it.row.name === name)) out.push(it);
      });
    });
    return out;
  }

  var hover = q.get('hover');
  document.body.setAttribute('data-demo-hover', hover || '(none)');
  document.body.setAttribute('data-demo-rows', String(rows('bar').length));
  if (hover) {
    var x = TW.PAD_L + TW.plotW() * 0.45;
    var y = null;
    if (hover === 'mark') {
      var mr = TW.markRows()[0];
      if (mr && mr.events.length > 3) {
        x = TW.xOf(mr.events[3][0]);
        y = TW.PAD_T + 8;
      }
    } else {
      var want = { lane: 'bar', metric: 'metric', thread: 'thread' }[hover] || hover;
      var it = rows(want)[0];
      if (it) y = it.y + TW.ROW / 2;
    }
    if (q.get('at') === 'edge') {      // 贴近右下角：验证浮层自动翻转、不溢出视口
      x = TW.W() - 26;
      y = TW.height() - (TW.PAD_B + 8);
    }
    if (y != null) fire('mousemove', x, y);
  }

  // ?settings=1：验证 setSpan 立刻落盘 + flushSettings/applySettings 的返回
  if (q.get('settings')) {
    Timeline.setSpan(4000);
    var raw = '(none)';
    try { raw = localStorage.getItem('mpvtw.settings') || '(none)'; } catch (e) { raw = 'ERR ' + e.message; }
    document.body.setAttribute('data-settings', raw);
    document.body.setAttribute('data-flush', String(Timeline.flushSettings()));
    var applied = Timeline.applySettings({ spanMs: 8000, collapsed: ['metric'] });
    document.body.setAttribute('data-apply', JSON.stringify(applied));
    document.body.setAttribute('data-after-apply', JSON.stringify({
      spanMs: TW.S.spanMs,
      collapsed: Array.from(TW.S.collapsed),
      view: [Math.round(TW.S.view.t0), Math.round(TW.S.view.t1)],
    }));
  }

  // ?legacy=1：旧键 mpvtw.laneOrder / mpvtw.mergeParallel 的迁移
  if (q.get('legacy')) {
    try {
      localStorage.setItem('mpvtw.laneOrder', JSON.stringify({
        groups: ['thread', 'codec'], trace: [], metric: [],
      }));
      localStorage.setItem('mpvtw.mergeParallel', '1');
      localStorage.removeItem('mpvtw.settings');
    } catch (e) { /* 忽略：隐私模式下写不了 */ }
    TW.persist.load();
    document.body.setAttribute('data-groups', TW.groupSeq().join(','));
    document.body.setAttribute('data-merge', String(TW.S.mergeParallel));
    var nk = '(none)';
    try { nk = localStorage.getItem('mpvtw.settings') || '(none)'; } catch (e) { nk = 'ERR'; }
    document.body.setAttribute('data-newkey', nk);
  }

  var dragRow = q.get('dragrow');
  if (dragRow) {
    var target = rows('bar', dragRow)[0] || rows('metric', dragRow)[0] || rows('thread', dragRow)[0];
    if (target) {
      var rx = TW.PAD_L - 60;             // 落在左侧标签区，才是"拖泳道行"
      var ry = target.y + TW.ROW / 2;
      fire('mousedown', rx, ry, cv);
      fire('mousemove', rx, ry + TW.ROW + 6);
      document.body.setAttribute('data-rows-before', TW.barRows().map(function (r) { return r.name; }).join(','));
      fire('mouseup', rx, ry + TW.ROW + 6);
      document.body.setAttribute('data-rows-after', TW.barRows().map(function (r) { return r.name; }).join(','));
    }
  }

  var drag = q.get('drag');
  if (drag) {
    var grp = null;
    TW.layout().forEach(function (g) {
      if (!grp && (drag === 'group' || g.group === drag)) grp = g;
    });
    if (grp) {
      var x0 = 120;                       // 避开左侧三角热区，落在"拖整组"上
      var y0 = grp.y + 10;
      fire('mousedown', x0, y0, cv);
      // 往下拖三行，停在原地不松手：指示线 + 浮起标签 + 被拖组半透明
      fire('mousemove', x0, y0 + TW.ROW * 3 + 6);
      document.body.setAttribute('data-groups-before', TW.groupSeq().join(','));
      if (q.get('commit')) {              // 松手才提交：验证顺序真的变了
        fire('mouseup', x0, y0 + TW.ROW * 3 + 6);
        document.body.setAttribute('data-groups-after', TW.groupSeq().join(','));
        document.body.setAttribute('data-dragui', String(!!TW.S.dragUI));
      } else if (q.get('cancel')) {       // Esc 取消：顺序必须不变
        window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape', bubbles: true }));
        document.body.setAttribute('data-groups-after', TW.groupSeq().join(','));
        document.body.setAttribute('data-dragui', String(!!TW.S.dragUI));
      }
    }
  }
})();
"""


# ---------------------------------------------------------------- 生成

def build(out_html=None, title="mpv threadwatch · web 模块预览"):
    out_dir = os.path.join(ROOT, "out")
    os.makedirs(out_dir, exist_ok=True)
    if out_html is None:
        out_html = os.path.join(out_dir, "preview.html")

    data = render_html.slim(demo_summary(), 0.002, merge_parallel=False)

    html = render_html.build_page(title, data, js=scripts())
    # 演示脚本挂在 mount 之后（同一个 <script> 里，所以能直接用 DATA/TW）
    html = html.replace("Timeline.mount(DATA);",
                        "Timeline.mount(DATA);\n" + DEMO_JS, 1)

    with open(out_html, "w", encoding="utf-8") as f:
        f.write(html)
    return out_html


def main(argv):
    out = None
    if "--out" in argv:
        out = argv[argv.index("--out") + 1]
    path = build(out)
    print("preview:", path, os.path.getsize(path), "bytes")
    print("modules:", ", ".join(manifest_files()))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
