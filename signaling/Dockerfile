# The signalling service is deliberately small: it relays WebRTC negotiation
# and room-clock messages only.  Audio and video never pass through it.
FROM node:22-alpine

WORKDIR /app
ENV NODE_ENV=production

COPY package.json package-lock.json ./
RUN npm ci --omit=dev --ignore-scripts

# Hangout rooms turn RTMP broadcasts into HLS with ffmpeg.
RUN apk add --no-cache ffmpeg

COPY *.js ./
COPY games ./games

EXPOSE 8787
USER node
CMD ["node", "server.js"]
