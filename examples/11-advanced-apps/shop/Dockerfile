# From the root of the repository: docker compose -f examples/11-advanced-apps/shop/compose.yml up --build
FROM debian:trixie-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ cmake ninja-build
COPY . /src
RUN cmake -S /src -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release -DQBUEM_BUILD_TESTS=OFF -DQBUEM_BUILD_BENCH=OFF \
 && cmake --build /build --target shop_example \
 && install -D "$(find /build -name shop_example -type f)" /out/shop

FROM debian:trixie-slim
RUN apt-get update && apt-get install -y --no-install-recommends libstdc++6 && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/shop /usr/local/bin/shop
USER nobody
ENTRYPOINT ["/usr/local/bin/shop"]
