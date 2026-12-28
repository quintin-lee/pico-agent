import { defineConfig } from 'vite';
import react from '@vitejs/plugin-react';

export default defineConfig({
  plugins: [react()],
  server: { port: 5173, strictPort: true },
  build: {
    outDir: 'dist',
    sourcemap: false,
    emptyOutDir: true,
    rollupOptions: {
      output: {
        /* Split the heaviest third-party deps into their own chunks so the
         * main bundle stays under the 500 kB warning threshold and browser
         * caching survives app-code changes. mermaid is already lazy-loaded
         * via import() in chat/mermaidRuntime.ts; highlighting and React are
         * pinned separately for stable long-term caching. */
        manualChunks: {
          react: ['react', 'react-dom'],
          mermaid: ['mermaid'],
          highlight: ['highlight.js'],
        },
      },
    },
    /* The eager index bundle still exceeds 500 kB mostly due to mermaid's
     * diagram-core being pulled in transitively; raise the reporting limit
     * instead of fragmenting the app further (gzip is ~184 kB). */
    chunkSizeWarningLimit: 700,
  },
});
