Ext.ns("SYNO.SDS.RKNPUMotion");

SYNO.SDS.RKNPUMotion.App = Ext.extend(SYNO.SDS.AppInstance, {
  appWindowName: "SYNO.SDS.RKNPUMotion.MainWindow"
});

SYNO.SDS.RKNPUMotion.MainWindow = Ext.extend(SYNO.SDS.AppWindow, {
  constructor: function (config) {
    var me = this;
    var iframeId = Ext.id(null, "rk-npu-motion-iframe-");

    var iframeUrl = "webman/3rdparty/RKNPUMotion/index.html?v=__SPK_VERSION__&_=" + Date.now();
    var winCfg = Ext.apply({
      title: "RK NPU 监控检测",
      icon: "webman/3rdparty/RKNPUMotion/images/icon_16.png",
      dsmStyle: "v5",
      cls: "syno-app-rk-npu-motion",
      width: 1080,
      height: 700,
      minWidth: 720,
      minHeight: 480,
      resizable: true,
      maximizable: true,
      minimizable: true,
      border: false,
      plain: true,
      layout: "fit",
      bodyStyle: "padding:0;overflow:hidden;",
      items: [
        new Ext.BoxComponent({
          autoEl: {
            tag: "iframe",
            id: iframeId,
            src: iframeUrl,
            frameborder: "0",
            allow: "clipboard-write",
            style: "width:100%;height:100%;border:0;display:block;background:#f4f6f9;"
          }
        })
      ]
    }, config);

    SYNO.SDS.RKNPUMotion.MainWindow.superclass.constructor.call(me, winCfg);

    var setIframePointer = function (val) {
      var el = document.getElementById(iframeId);
      if (el) {
        el.style.pointerEvents = val;
      }
    };

    me.on("afterrender", function () {
      if (me.dd) {
        var origStart = me.dd.startDrag;
        me.dd.startDrag = function () {
          setIframePointer("none");
          return origStart.apply(this, arguments);
        };
        var origEnd = me.dd.endDrag;
        me.dd.endDrag = function () {
          setIframePointer("auto");
          return origEnd.apply(this, arguments);
        };
      }
      if (me.resizer) {
        me.resizer.on("beforeresize", function () { setIframePointer("none"); });
        me.resizer.on("resize", function () { setIframePointer("auto"); });
      }
    });
  }
});
