# syntax=docker/dockerfile:1
# React console served by nginx. Build context: repository root.
FROM node:26-alpine AS build
WORKDIR /app
COPY console/package.json console/package-lock.json ./
RUN npm ci
COPY console/ ./
ARG VITE_GRAFANA_URL=http://localhost:13001
ENV VITE_GRAFANA_URL=${VITE_GRAFANA_URL}
RUN npm run build

FROM nginx:alpine AS runtime
COPY deploy/docker/nginx.conf /etc/nginx/conf.d/default.conf
COPY --from=build /app/dist /usr/share/nginx/html
EXPOSE 80
HEALTHCHECK --interval=10s --timeout=3s CMD wget -qO- http://127.0.0.1/ >/dev/null || exit 1
