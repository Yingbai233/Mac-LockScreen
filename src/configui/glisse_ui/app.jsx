import React, { useEffect, useState } from "react";
import { createRoot } from "react-dom/client";
import { Button, Input, Slider, Switch } from "glisse";

const titles = {
  zh: { 0: "外观", 4: "高级", 5: "关于", 6: "液态玻璃细分调试" },
  en: { 0: "Appearance", 4: "Advanced", 5: "About", 6: "Liquid Glass Tuning" },
};

function post(...parts) {
  const webview = window.chrome && window.chrome.webview;
  if (webview) webview.postMessage(parts.join("\t"));
}

function formatValue(row) {
  const v = Number(row.value) || 0;
  if (row.uid === 1) return `${Math.round(v * 100)}%`;
  if (row.uid === 25) return `${Math.round(v)}%`;
  if (row.uid === 27) return `${Math.round(v)} fps`;
  if (row.uid === 30) return `${Math.round(v)} ms`;
  return `${Math.round(v)}`;
}

function App() {
  const [state, setState] = useState(null);
  const [loaded, setLoaded] = useState(false);

  useEffect(() => {
    const webview = window.chrome && window.chrome.webview;
    if (!webview) return;
    const onMessage = (event) => {
      if (event.data && typeof event.data === "object") setState(event.data);
    };
    webview.addEventListener("message", onMessage);
    post("ready");
    return () => webview.removeEventListener("message", onMessage);
  }, []);

  const patchRow = (uid, patch) => {
    setState((prev) => prev ? {
      ...prev,
      rows: prev.rows.map((r) => r.uid === uid ? { ...r, ...patch } : r),
    } : prev);
  };

  const rows = state ? state.rows : [];
  const zh = state ? state.zh : true;
  const page = state ? state.page : 0;
  const pageTitle = (titles[zh ? "zh" : "en"][page]) || "";

  const renderRow = (row, index) => {
    if (row.type === 0) {
      return (
        <div className="row" key={`${row.type}-${row.uid}`}>
          <div className="rowLabel">{row.label}</div>
          <Switch
            aria-label={row.label}
            checked={!!row.value}
            onCheckedChange={(checked) => {
              patchRow(row.uid, { value: checked });
              post("toggle", String(row.uid), checked ? "1" : "0");
            }}
          />
        </div>
      );
    }
    if (row.type === 2) {
      return (
        <div className={"row sliderRow" + (page === 6 ? " compact" : "")} key={`${row.type}-${row.uid}`}>
          <div className="sliderHead">
            <div className="rowLabel">{row.label}</div>
            <div className="value">{formatValue(row)}</div>
          </div>
          <div className="sliderWrap">
            <Slider
              aria-label={row.label}
              value={Number(row.value) || 0}
              min={row.min}
              max={row.max}
              step={1}
              onValueChange={(value) => {
                patchRow(row.uid, { value });
                post("slider", String(row.uid), String(value));
              }}
              style={{ width: "100%" }}
            />
          </div>
        </div>
      );
    }
    if (row.type === 3) {
      return (
        <div className="row textRow" key={`${row.type}-${row.uid}`}>
          <div className="textLabel">
            <div className="rowLabel">{row.label}</div>
            {row.hint ? <div className="rowHint">{row.hint}</div> : null}
          </div>
          <div className="textControl">
            <Input
              aria-label={row.label}
              value={row.value || ""}
              placeholder={row.hint || ""}
              clearable={false}
              size="md"
              onValueChange={(value) => {
                patchRow(row.uid, { value });
                post("text", String(row.uid), value);
              }}
              style={{ width: "100%" }}
            />
          </div>
        </div>
      );
    }
    if (row.type === 7) {
      return (
        <div className="row" key={`${row.type}-${row.uid}`}>
          <div className="rowLabel">{row.label}</div>
          <div className="infoValue">{row.hint || row.value || ""}</div>
        </div>
      );
    }
    if (row.type === 8) {
      return (
        <div className="folderBlock" key={`${row.type}-${row.uid}`}>
          <div className="folderHead">
            <div className="rowLabel">{row.label}</div>
            <Button size="md" onClick={() => post("folder", String(row.uid))}>
              {zh ? "选择目录…" : "Choose folder…"}
            </Button>
          </div>
          <div className="folderPath">{row.value || row.hint || ""}</div>
        </div>
      );
    }
    if (row.type === 4) {
      return (
        <div className="actions" key={`${row.type}-${row.uid}`}>
          <Button
            size="lg"
            variant={row.action === 2 ? "filled" : "glass"}
            destructive={row.action === 1}
            onClick={() => post("action", String(row.action))}
          >
            {row.label}
          </Button>
        </div>
      );
    }
    return null;
  };

  return (
    <div className="stage" data-theme="dark">
      <img
        className="backdrop"
        src="sonoma.webp"
        data-glisse-backdrop=""
        alt=""
        draggable={false}
        onLoad={() => setLoaded(true)}
      />
      <div className="content">
        {state ? (
          <>
            <div className="header">
              <div className="eyebrow">Mac-LockScreen</div>
              <h1>{pageTitle}</h1>
            </div>
            <div className="rows">{loaded ? rows.map(renderRow) : null}</div>
          </>
        ) : null}
      </div>
    </div>
  );
}

createRoot(document.getElementById("root")).render(<App />);
