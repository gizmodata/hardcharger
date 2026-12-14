import { type Connection, ChargewireError } from "@gizmodata/chargewire";
import { act, cleanup, renderHook } from "@testing-library/react";
import { createElement, type ReactNode } from "react";
import { afterEach, describe, expect, it } from "vitest";

import { profileView, useServerProfileDefault } from "../../src/lib/profileSetting";
import { TabSession, type Where, profileSettingSql } from "../../src/lib/tabSession";
import { type AppSession, SessionContext } from "../../src/session";

afterEach(cleanup);

interface Fake {
  id: string;
  profile: string;
  readOnly: boolean;
  gone: boolean;
  ran: string[];
}

/** Sessions as Hardcharger keeps them: each its own capture_query_profile, the server's when unset. */
function server(o: { global?: string; supported?: boolean; readOnly?: boolean } = {}) {
  const made: Fake[] = [];
  const open = async (where?: Where): Promise<Connection> => {
    const f: Fake = {
      id: `s_${made.length + 1}`,
      profile: o.global ?? "off",
      readOnly: o.readOnly === true || where?.readOnly === true,
      gone: false,
      ran: [],
    };
    made.push(f);
    const gone = () => new ChargewireError({ code: "session_not_found", status: 404 });
    const conn = {
      sessionId: f.id,
      getSession: async () => {
        if (f.gone) throw gone();
        return { session_id: f.id, options: { read_only: f.readOnly }, transaction: "none" };
      },
      query: async (sql: string) => {
        if (f.gone) throw gone();
        f.ran.push(sql);
        if (sql === profileSettingSql) {
          // An older server: no hardcharger_settings() table function.
          if (o.supported === false) {
            throw new ChargewireError({
              code: "sql_error",
              status: 400,
              message: "hardcharger_settings does not exist",
            });
          }
          return { get: () => ({ toJSON: () => ({ value: f.profile }) }) };
        }
        return { get: () => undefined };
      },
      execute: async (sql: string) => {
        if (f.gone) throw gone();
        f.ran.push(sql);
        const mode = /^SET (?:SESSION )?hardcharger\.capture_query_profile = '(\w+)'$/.exec(sql)?.[1];
        if (mode) {
          // As settings.cc CheckReadOnlySetting: hardcharger settings other than timeouts and tags.
          if (f.readOnly) {
            throw new ChargewireError({
              code: "read_only",
              status: 400,
              message: "This Hardcharger setting is not allowed in a read-only session",
            });
          }
          f.profile = mode;
        }
        return null;
      },
      close: async () => {},
    };
    return conn as unknown as Connection;
  };
  return { made, open };
}

const here = { catalog: "memory", schema: "main" };
const setSql = (mode: string) => `SET SESSION hardcharger.capture_query_profile = '${mode}'`;

describe("TabSession: the Profile choice", () => {
  it("is applied to the open session at once, and read back", async () => {
    const { made, open } = server();
    const s = new TabSession(open);
    await s.connection(here);
    // The server's mode, which the control reads on its own connection: nothing ran here.
    expect(s.profile).toBeUndefined();
    expect(made[0]!.ran).toEqual([]);
    await s.setProfile(here, "standard");
    expect(made[0]!.profile).toBe("standard");
    expect(s.profile).toBe("standard");
    expect(s.profileChoice).toBe("standard");
  });

  it("chosen before the session opens, is set on it when it opens", async () => {
    const { made, open } = server();
    const s = new TabSession(open);
    await s.setProfile(here, "detailed");
    expect(made).toHaveLength(0);
    await s.run(here, (c) => c.execute("SELECT 1"));
    expect(made[0]!.ran).toEqual([setSql("detailed"), "SELECT 1"]);
    expect(s.profile).toBe("detailed");
  });

  it("is set again on the session that replaces a lost one, and the run goes on there", async () => {
    const { made, open } = server({ global: "off" });
    const s = new TabSession(open);
    await s.connection(here);
    await s.setProfile(here, "standard");
    made[0]!.gone = true;
    await s.run(here, (c) => c.execute("SELECT 2"));
    expect(made).toHaveLength(2);
    expect(made[1]!.profile).toBe("standard");
    expect(made[1]!.ran).toEqual([setSql("standard"), "SELECT 2"]);
    expect(s.profile).toBe("standard");
    // And on the one after New session.
    await s.close();
    await s.connection(here);
    expect(made[2]!.profile).toBe("standard");
  });

  it("a SET in the tab's SQL shows at the next read, and replaces the choice", async () => {
    const { made, open } = server();
    const s = new TabSession(open);
    await s.setProfile(here, "standard");
    const sql = "SET hardcharger.capture_query_profile = 'detailed'";
    await s.run(here, (c) => c.execute(sql));
    s.noteStatement(sql);
    await s.refresh(here);
    expect(s.profile).toBe("detailed");
    expect(s.profileChoice).toBeUndefined();
    expect(made[0]!.profile).toBe("detailed");
  });

  it("a read-only session refuses it: profile null (the control hides), the session stays", async () => {
    const { made, open } = server();
    const s = new TabSession(open);
    await s.connection({ ...here, readOnly: true });
    await expect(s.setProfile(here, "standard")).rejects.toMatchObject({ code: "read_only" });
    expect(s.profile).toBeNull();
    expect(s.profileChoice).toBeUndefined();
    expect(made).toHaveLength(1);
    expect(made[0]!.profile).toBe("off");
  });

  it("a choice a new read-only session refuses doesn't stop it opening", async () => {
    const { made, open } = server({ readOnly: true });
    const s = new TabSession(open);
    await s.setProfile(here, "standard");
    await s.run(here, (c) => c.execute("SELECT 3"));
    expect(made[0]!.ran).toEqual([setSql("standard"), "SELECT 3"]);
    expect(s.profile).toBeNull();
  });

  it("a server without the setting: a SET of it in the tab's SQL reads null (the control hides)", async () => {
    const { open } = server({ supported: false });
    const s = new TabSession(open);
    const sql = "SET hardcharger.capture_query_profile = 'standard'";
    await s.run(here, (c) => c.execute(sql));
    s.noteStatement(sql);
    await s.refresh(here);
    expect(s.profile).toBeNull();
  });

  it("refuses a mode the server doesn't have", async () => {
    const { open } = server();
    const s = new TabSession(open);
    await expect(s.setProfile(here, "loud" as "off")).rejects.toThrow("Invalid profile mode");
  });
});

describe("the editor's Profile control", () => {
  const base = { session: undefined, choice: undefined, serverDefault: "off" as const, readOnly: false };
  it("shows the server's mode before the tab's session opens, or the tab's choice", () => {
    expect(profileView(base)).toBe("off");
    expect(profileView({ ...base, choice: "standard" })).toBe("standard");
  });
  it("shows what the open session runs", () => {
    expect(profileView({ ...base, session: "detailed", choice: "standard" })).toBe("detailed");
    expect(profileView({ ...base, session: "standard", serverDefault: null })).toBe("standard");
  });
  it("hides on a server without the setting, a refusal, or a read-only session", () => {
    expect(profileView({ ...base, serverDefault: null })).toBeUndefined();
    expect(profileView({ ...base, session: null })).toBeUndefined();
    expect(profileView({ ...base, session: "off", readOnly: true })).toBeUndefined();
    expect(profileView({ ...base, serverDefault: undefined })).toBeUndefined();
  });
});

describe("the server's mode shown when the tab has no choice", () => {
  /** The app's own connection; `global` is what SET GLOBAL last made it. */
  function app() {
    const state = { global: "off", asked: 0 };
    const connection = {
      query: async (sql: string) => {
        expect(sql).toBe(profileSettingSql);
        state.asked++;
        return { get: () => ({ toJSON: () => ({ value: state.global }) }) };
      },
    };
    const session = { connection, checkSignIn: () => false } as unknown as AppSession;
    const wrapper = ({ children }: { children: ReactNode }) =>
      createElement(SessionContext, { value: session }, children);
    return { state, wrapper };
  }

  it("is read again on window focus and on reread(), so a SET GLOBAL made elsewhere shows", async () => {
    const { state, wrapper } = app();
    const hook = renderHook(() => useServerProfileDefault("", true, true), { wrapper });
    await act(async () => {});
    expect(hook.result.current.value).toBe("off");
    state.global = "standard";
    await act(async () => {
      window.dispatchEvent(new Event("focus"));
    });
    expect(hook.result.current.value).toBe("standard");
    state.global = "detailed";
    await act(async () => {
      hook.result.current.reread();
    });
    expect(hook.result.current.value).toBe("detailed");
    expect(state.asked).toBe(3);
  });

  it("with a choice of the tab's own, focus reads nothing", async () => {
    const { state, wrapper } = app();
    const hook = renderHook(() => useServerProfileDefault("", true, false), { wrapper });
    await act(async () => {});
    state.global = "standard";
    await act(async () => {
      window.dispatchEvent(new Event("focus"));
      hook.result.current.reread();
    });
    expect(hook.result.current.value).toBe("off");
    expect(state.asked).toBe(1);
  });
});
