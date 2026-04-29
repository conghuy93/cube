FROM alpine:3.20
RUN apk add --no-cache ffmpeg
WORKDIR /data
ENTRYPOINT ["ffmpeg", "-i"]
CMD ["--help"]
