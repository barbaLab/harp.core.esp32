FROM espressif/idf:release-v6.1

RUN apt-get update && apt-get install -y --no-install-recommends \
    udev \
    && rm -rf /var/lib/apt/lists/*

RUN echo ". /opt/esp/idf/export.sh" >> /root/.bashrc

WORKDIR /workspaces
CMD [ "/bin/bash" ]