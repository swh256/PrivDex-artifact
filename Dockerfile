# Ubuntu 24.04 with everything needed to build, test and run the artifact:
#   docker build -t privdex .
#   docker run -it --shm-size=8g privdex
# The MPI ranks exchange messages through /dev/shm. The tests fit in the default
# of 64 MB; --shm-size leaves room for larger tables.
FROM ubuntu:24.04

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential ca-certificates cmake git ninja-build \
        openmpi-bin libopenmpi-dev libssl-dev libboost-program-options-dev libreadline-dev \
        python3 python3-venv \
    && rm -rf /var/lib/apt/lists/*

# mpirun refuses to start as root without the first two settings. The third one
# avoids a copy mechanism that needs ptrace, which containers restrict.
ENV OMPI_ALLOW_RUN_AS_ROOT=1 \
    OMPI_ALLOW_RUN_AS_ROOT_CONFIRM=1 \
    OMPI_MCA_btl_vader_single_copy_mechanism=none

WORKDIR /privdex
COPY . .
# The licence texts of DuckDB stay in external/duckdb/licenses.
RUN scripts/setup.sh && rm -rf external/duckdb/source external/duckdb/build
RUN python3 -m venv .venv && .venv/bin/pip install --no-cache-dir -r requirements.txt
ENV PATH="/privdex/.venv/bin:${PATH}"

CMD ["bash"]
