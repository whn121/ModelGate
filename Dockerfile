FROM ubuntu:24.04 AS build
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends build-essential cmake libcurl4-openssl-dev nlohmann-json3-dev libssl-dev libhiredis-dev default-libmysqlclient-dev && rm -rf /var/lib/apt/lists/*
WORKDIR /src
COPY CMakeLists.txt ./
COPY console ./console
COPY include ./include
COPY src ./src
COPY tests ./tests
RUN cmake -S . -B /build -DCMAKE_BUILD_TYPE=Release && cmake --build /build --target modelgate -j2
FROM ubuntu:24.04
RUN apt-get update && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends libcurl4t64 libssl3t64 libhiredis1.1.0 libmysqlclient21 ca-certificates && rm -rf /var/lib/apt/lists/* && useradd --uid 10001 --create-home modelgate && mkdir -p /var/lib/modelgate && chown modelgate:modelgate /var/lib/modelgate
COPY --from=build /build/modelgate /usr/local/bin/modelgate
USER modelgate
WORKDIR /tmp
EXPOSE 8080
ENTRYPOINT ["/usr/local/bin/modelgate"]
CMD ["--config=/etc/modelgate/modelgate.json"]
