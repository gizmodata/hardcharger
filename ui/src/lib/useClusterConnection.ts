import { useEffect, useState } from "react";
import { useSession } from "../session";
import { distributionMode } from "./tabSession";

/**
 * Whether the server is a cluster member: it advertises the distribution option only then.
 * Undefined until the server has answered (or when `server` is undefined).
 */
export function useClusterConnection(server: string | undefined): boolean | undefined {
  const app = useSession();
  const [cluster, setCluster] = useState<boolean>();
  useEffect(() => {
    if (server === undefined) return;
    let live = true;
    const connection = server ? app.servers.connection(server) : Promise.resolve(app.connection);
    connection
      .then((conn) => conn.getSession())
      .then(
        (doc) => live && setCluster(distributionMode(doc.options?.["hardcharger_distribution"]) !== undefined),
        (err: unknown) => {
          if (live && !app.checkSignIn(err)) setCluster(false);
        },
      );
    return () => {
      live = false;
    };
  }, [app, server]);
  return cluster;
}
