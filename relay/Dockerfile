FROM python:3.12-slim
WORKDIR /app
COPY requirements.txt .
RUN pip install --no-cache-dir -r requirements.txt
# ssh client for the Zoetrope tool (key and known_hosts in data/ssh)
RUN apt-get update && apt-get install -y --no-install-recommends openssh-client && rm -rf /var/lib/apt/lists/*
# Himalaya CLI (email, IMAP/SMTP) for the relay's email tools: pinned release, checksum verified, static binary
ARG HIMALAYA_VERSION=v3.0.0
ARG HIMALAYA_SHA256=508514408465f03578b36d2c57e7ad5bbcfd023193931d7524a3a36664a2128b
RUN python -c "import hashlib,io,tarfile,urllib.request; \
d=urllib.request.urlopen('https://github.com/pimalaya/himalaya/releases/download/${HIMALAYA_VERSION}/himalaya.x86_64-linux.tgz',timeout=120).read(); \
assert hashlib.sha256(d).hexdigest()=='${HIMALAYA_SHA256}', 'himalaya checksum mismatch'; \
t=tarfile.open(fileobj=io.BytesIO(d)); t.extract(t.getmember('himalaya'), '/usr/local/bin')" \
 && chmod 755 /usr/local/bin/himalaya && himalaya --version
COPY relay.py setup_agent.py ./
EXPOSE 8780
CMD ["python", "-u", "relay.py"]
