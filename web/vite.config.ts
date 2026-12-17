import { defineConfig } from "vite";
import react from "@vitejs/plugin-react";
import http from "node:http";
import path from "path";

// Default to the local Host, which discovers the USB-NCM address.
// WebSocket upgrades stay same-origin in the browser to avoid CORS/PNA issues.
export default defineConfig(({ mode }) => {
  const isFirmwareBuild = mode === "firmware" || Boolean(process.env.VITE_OUT_DIR);
  const debuggerTarget =
    process.env.VITE_DEBUGGER_TARGET || process.env.LINKR_BOARD_URL || "http://127.0.0.1:8787";

  return {
    base: process.env.VITE_BASE_PATH || "/",
    publicDir: isFirmwareBuild ? false : undefined,
    plugins: [react()],
    build: {
      outDir: process.env.VITE_OUT_DIR || "dist",
      emptyOutDir: true,
      cssCodeSplit: !isFirmwareBuild,
      modulePreload: isFirmwareBuild ? false : undefined,
      rollupOptions: {
        output: {
          inlineDynamicImports: isFirmwareBuild ? true : undefined,
          entryFileNames: "assets/app.js",
          chunkFileNames: "assets/[name].js",
          assetFileNames: "assets/app[extname]",
        },
      },
      rolldownOptions: {
        output: {
          codeSplitting: isFirmwareBuild ? false : undefined,
          entryFileNames: "assets/app.js",
          chunkFileNames: "assets/[name].js",
          assetFileNames: "assets/app[extname]",
        },
      },
    },
    resolve: {
      alias: { "@": path.resolve(__dirname, "src") },
    },
    server: {
      host: "127.0.0.1",
      port: 5173,
      proxy: {
        "/api": {
          target: debuggerTarget,
          changeOrigin: false,
          configure(proxy) {
            const forward = (outgoing: http.ClientRequest, incoming: http.IncomingMessage) => {
              const host = process.env.LINKR_UPSTREAM_HOST || new URL(debuggerTarget).host;
              outgoing.setHeader("Host", host);
              // Rewrite only a same-origin dev request, never a foreign Origin.
              if (incoming.headers.origin === `http://${incoming.headers.host}`) {
                outgoing.setHeader("Origin", `http://${host}`);
              }
            };
            proxy.on("proxyReq", forward);
            proxy.on("proxyReqWs", forward);
          },
          ws: true,
          // WebSocket upgrades keep an upstream socket occupied for their
          // entire lifetime. Allow all four firmware live sessions while
          // retaining four independent slots for status/control requests.
          // Keeping this aligned with CONFIG_HTTP_SERVER_MAX_CLIENTS avoids
          // the proxy surfacing an empty 502 while the board is still healthy.
          agent: new http.Agent({ keepAlive: true, maxSockets: 8, maxFreeSockets: 2 }),
        },
      },
    },
  };
});
