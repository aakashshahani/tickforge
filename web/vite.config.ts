import { resolve } from "node:path";
import { defineConfig } from "vite";

export default defineConfig({
  base: "./",
  build: {
    target: "es2022",
    assetsInlineLimit: 0,
    rollupOptions: {
      input: {
        home: resolve(__dirname, "index.html"),
        live: resolve(__dirname, "live.html"),
        play: resolve(__dirname, "play.html"),
      },
    },
  },
});
