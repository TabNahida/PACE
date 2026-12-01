FROM martenseemann/quic-network-simulator-endpoint@sha256:78d81987a522d543e0781f89c46954a6427588f891b52456f744391ac2b9909b AS build
RUN apt-get update && apt-get install -y build-essential git cmake curl unzip pkg-config
RUN git clone --depth 1 --branch v3.1.2 --recurse-submodules --shallow-submodules https://github.com/xmake-io/xmake /tmp/xmake && \
    cd /tmp/xmake && ./configure && make -j4 && make install
ENV XMAKE_ROOT=y
WORKDIR /pace
COPY xmake.lua .
COPY xmake xmake
COPY include include
COPY src src
COPY modules modules
COPY tests tests
RUN xmake f -y -m release --quic=y --quic_backend=native --http3=y --tests=y && \
    xmake build -j4 pace_quic_interop_endpoint && \
    cp build/linux/*/release/pace_quic_interop_endpoint /tmp/endpoint

FROM martenseemann/quic-network-simulator-endpoint@sha256:78d81987a522d543e0781f89c46954a6427588f891b52456f744391ac2b9909b
RUN apt-get update && apt-get install -y --no-install-recommends python3 && rm -rf /var/lib/apt/lists/*
COPY --from=build /tmp/endpoint /pace/pace_quic_interop_endpoint
COPY tests/interop/quic/run_endpoint.py /pace/run_endpoint.py
ENTRYPOINT ["python3", "/pace/run_endpoint.py"]
