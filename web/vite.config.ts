import { resolve } from "node:path";
import { defineConfig } from "vite";

export default defineConfig({
  base: "./",
  // the bot worker gets its own Content-Security-Policy by this name (public/vercel.json)
  worker: { format: "es", rollupOptions: { output: { entryFileNames: "assets/bot-[name]-[hash].js" } } },
  build: {
    target: "es2022",
    assetsInlineLimit: 0,
    rollupOptions: {
      input: {
        home: resolve(__dirname, "index.html"),
        live: resolve(__dirname, "live.html"),
        play: resolve(__dirname, "play.html"),
        lab: resolve(__dirname, "lab.html"),
      },
    },
  },
});
