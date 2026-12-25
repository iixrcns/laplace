# syntax=docker/dockerfile:1
# NestJS control plane. Build context: repository root.
FROM node:26-alpine AS build
WORKDIR /app
COPY control-plane/package.json control-plane/package-lock.json ./
RUN npm ci
COPY control-plane/ ./
RUN npm run build

FROM node:26-alpine AS deps
WORKDIR /app
COPY control-plane/package.json control-plane/package-lock.json ./
# Production deps only; the prisma CLI is added back for `migrate deploy` in the entrypoint.
RUN npm ci --omit=dev \
 && PRISMA_V=$(node -p "require('./package.json').devDependencies.prisma") \
 && npm install --no-save --no-audit --no-fund "prisma@${PRISMA_V}" \
 && npm cache clean --force

FROM node:26-alpine AS runtime
ENV NODE_ENV=production PORT=3000 UPLOAD_DIR=/uploads \
    ENGINE_PROTO_PATH=/app/proto/engine_admin.proto
WORKDIR /app
COPY --from=deps /app/node_modules ./node_modules
COPY --from=build /app/dist ./dist
COPY --from=build /app/src/generated ./src/generated
COPY control-plane/package.json control-plane/prisma.config.ts ./
COPY control-plane/prisma ./prisma
COPY engine/proto/engine_admin.proto ./proto/engine_admin.proto
COPY deploy/docker/control-plane-entrypoint.sh /usr/local/bin/entrypoint.sh
RUN chmod +x /usr/local/bin/entrypoint.sh && mkdir -p /uploads && chown node:node /uploads
USER node
VOLUME /uploads
EXPOSE 3000
HEALTHCHECK --interval=10s --timeout=3s --start-period=20s --retries=6 \
  CMD wget -qO- http://127.0.0.1:3000/api/config >/dev/null || exit 1
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
CMD ["node", "dist/main.js"]
