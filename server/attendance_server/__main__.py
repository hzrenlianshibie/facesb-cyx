import argparse
from dataclasses import replace
import os

import uvicorn

from .app import create_app
from .config import DEFAULT_PORT, load_settings, normalize_root_path


def main() -> None:
    parser = argparse.ArgumentParser(description="Run the local attendance service.")
    parser.add_argument("--demo", action="store_true", help="Use a separate database with simulated members.")
    parser.add_argument("--port", type=int, default=DEFAULT_PORT)
    parser.add_argument("--host", default=os.getenv("ATTENDANCE_HOST", "127.0.0.1"))
    parser.add_argument("--root-path", default=os.getenv("ATTENDANCE_ROOT_PATH", ""))
    parser.add_argument("--proxy-headers", action="store_true",
                        default=os.getenv("ATTENDANCE_PROXY_HEADERS", "").lower() in ("1", "true", "yes"))
    args = parser.parse_args()
    if args.demo and args.host not in ("127.0.0.1", "localhost"):
        parser.error("Use normal mode and private credentials for a network listener.")
    if not 1 <= args.port <= 65535:
        parser.error("--port must be between 1 and 65535")
    try:
        settings = replace(load_settings(demo=args.demo), root_path=normalize_root_path(args.root_path))
    except ValueError as exc:
        parser.error(str(exc))
    uvicorn.run(create_app(settings), host=args.host, port=args.port,
                root_path=settings.root_path, proxy_headers=args.proxy_headers)


if __name__ == "__main__":
    main()
