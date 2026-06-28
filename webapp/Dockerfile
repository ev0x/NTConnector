# NTConnector monitor webapp - no npm dependencies, just Node core modules.
FROM node:20-alpine

WORKDIR /app
COPY server.js ./
COPY public ./public

# Defaults (override in docker-compose or `docker run -e`).
ENV BRIDGE_HOST=host.docker.internal \
    BRIDGE_PORT=36999 \
    NT_ACCOUNT=Sim101 \
    NT_SYMBOL="FGBL 09-26" \
    PORT=8080

EXPOSE 8080
CMD ["node", "server.js"]
