"""Send 256 MiB from memory to each nxtor LAN TCP test client."""

import argparse
import socket


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bind_address", help="IPv4 address of this PC on the local network")
    args = parser.parse_args()

    block = bytes(1024 * 1024)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind((args.bind_address, 62152))
        listener.listen(1)
        print(f"Listening on {args.bind_address}:62152. Press Ctrl+C to stop.", flush=True)
        while True:
            connection, peer = listener.accept()
            with connection:
                connection.settimeout(10)
                try:
                    for _ in range(256):
                        connection.sendall(block)
                    print(f"Sent 256 MiB to {peer[0]}.", flush=True)
                except OSError as error:
                    print(f"Transfer to {peer[0]} stopped ({error}).", flush=True)


if __name__ == "__main__":
    main()
