FROM espressif/idf:v5.5.4

WORKDIR /project

# Espressif's image activates the IDF environment in its entrypoint, so
# `docker run ... espressif/idf:v5.5.4 idf.py ...` just works.
# build.sh overrides these paths with bind mounts so the component cache
# survives between runs; the values here are sensible defaults for a plain
# `docker build` / `docker run` invocation.
ENV IDF_COMPONENT_CACHE_PATH=/root/.cache/idf_components

CMD ["idf.py", "build"]
