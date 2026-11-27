# Build environment for native PocketBook .app files using pocketbook-sdk5
FROM ubuntu:18.04 AS buildstage
ENV DEBIAN_FRONTEND=noninteractive TZ=Europe/Amsterdam

RUN dpkg --add-architecture i386

RUN apt-get update && \
    apt-get -y install zip wget git build-essential make ca-certificates \
    libc6:i386 libncurses5:i386 libstdc++6:i386 && \
    update-ca-certificates

ENV ROOTDIR=/pocketbook-toolchain
WORKDIR ${ROOTDIR}

# Pocketbook SDK5 toolchain (dynamic linking against inkview, same one used by pbjb)
RUN wget --timeout=20 --tries=2 https://github.com/ezdiy/pocketbook-sdk5/archive/master.tar.gz
RUN tar -xf master.tar.gz
RUN rm master.tar.gz

ENV PATH="${ROOTDIR}/pocketbook-sdk5-master/bin:${PATH}"

WORKDIR /src

CMD ["bash"]
