/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

// the last step of a focused asset, from the live entity to a saved and registered prefab

import { get_project_root } from "../shared_codebase.mjs";
import { world_asset_candidate_create, world_asset_register } from "../world_asset_catalog.mjs";
import { focused_command_timeout } from "./limits.mjs";
import { assistant_resource_directory, make_game_ready, track_owned_resource_paths } from "./resources.mjs";
import { wait_for_screenshot } from "./reviews.mjs";
import { asset_file_name } from "./roots.mjs";

// optimizes, saves, registers and photographs a focused asset
export async function finalize_asset(session)
{
  const { context, run, focused_asset } = session;
  session.asset_prefab = null;
  if (focused_asset && session.root_id)
  {
    session.ensure_time();
    session.asset_prefab = await run.stage(
      "Finalize Asset",
      "optimizing, saving, registering, and reviewing the asset",
      async () =>
      {
        context.finalizing_asset = true;
        context.finalization_restore_reserve_ms = 5000;
        let root_state_changed = false;
        try
        {
          session.ensure_time(5000);
          const activated = await run.tool(
            "entity_update",
            { id: session.root_id, active: true, transient: false },
            focused_command_timeout(context, 30000),
          );
          if (!activated?.ok)
          {
            throw new Error(activated?.error ?? "failed to activate asset root");
          }
          root_state_changed = true;
          session.ensure_time(5000);
          const game_ready = await make_game_ready(context, session.root_id);
          session.ensure_time(5000);
          const asset_type = session.revision?.asset_type ?? "prefab";
          let revision_mesh_path = "";
          if (asset_type === "mesh")
          {
            session.ensure_time(5000);
            const render_materials = await run.tool(
              "entity_render_materials",
              { id: session.root_id, include_descendants: true },
              focused_command_timeout(context, 30000),
            );
            if (!render_materials?.ok)
            {
              throw new Error(render_materials?.error ?? "failed to query the finalized mesh");
            }
            const mesh_paths = [
              ...new Set(
                (render_materials.materials ?? []).map((entry) => String(entry.mesh_path ?? entry.mesh ?? "").trim())
                  .filter(Boolean),
              ),
            ];
            if (mesh_paths.length === 0)
            {
              throw new Error("finalized mesh revision has no mesh path");
            }
            if (mesh_paths.length > 1)
            {
              throw new Error("finalized mesh revision has multiple mesh paths");
            }
            revision_mesh_path = mesh_paths[0];
          }
          const prefab_path = context.authoring_prefab_path ?? `${asset_file_name(session.root_name)}.prefab`;
          const saved = asset_type === "mesh"
            ? { ok: Boolean(revision_mesh_path), path: revision_mesh_path }
            : await run.tool(
                "prefab_save",
                { id: session.root_id, path: prefab_path },
                focused_command_timeout(context, 60000),
              );
          context.final_prefab_path = saved?.ok && asset_type === "prefab" ? saved.path ?? prefab_path : "";
          if (asset_type === "prefab")
          {
            track_owned_resource_paths(context, "prefab_save", { path: prefab_path }, saved);
          }
          let registration = null;
          if (saved?.ok)
          {
            try
            {
              session.ensure_time(5000);
              const registration_path =
                asset_type === "mesh" ? revision_mesh_path : session.revision ? saved.path : saved.path ?? prefab_path;
              if (!registration_path)
              {
                throw new Error("final prefab save returned no path");
              }
              registration = session.revision
                ? await world_asset_candidate_create(
                    get_project_root(),
                    await assistant_resource_directory(context),
                    {
                      asset_id: session.revision.asset_id,
                      candidate_path: registration_path,
                      generation: session.revision.candidate_generation,
                      replace_existing: true,
                      entity_count: game_ready?.renderers_after ?? null,
                      asset: {
                        name: session.revision.asset_name,
                        aliases: session.revision.aliases ?? [],
                        tags: session.revision.tags ?? [],
                        constraints: session.revision.constraints ?? {},
                      },
                    },
                  )
                : await world_asset_register(
                    get_project_root(),
                    await assistant_resource_directory(context),
                    {
                      type: asset_type,
                      asset_id: asset_file_name(session.root_name),
                      name: session.root_name,
                      path: registration_path,
                      aliases: [],
                      tags: [],
                      constraints: {},
                    },
                  );
              session.ensure_time(5000);
              track_owned_resource_paths(context, "world_asset_register", { path: registration_path }, registration);
            }
            catch (error)
            {
              registration = { ok: false, error: error.message };
            }
            context.latest_prefab_path =
              (session.revision ? registration?.candidate_path : registration?.asset?.path) ?? "";
            context.catalog_path = (session.revision ? registration?.manifest_path : registration?.catalog_path) ?? "";
          }
          session.ensure_time(5000);
          const preview = await run.tool(
            "mesh_doctor_preview_entity",
            { id: session.root_id },
            focused_command_timeout(context, 10000),
          );
          let camera = { ok: false, error: "asset preview was not ready for framing" };
          if (preview.ok)
          {
            camera = await run.tool(
              "mesh_doctor_set_view",
              { view: "perspective", zoom: 1 },
              focused_command_timeout(context, 10000),
            );
          }
          let screenshot = {
            ok: false,
            ready: false,
            error: preview.ok ? "mesh doctor camera was not ready" : "asset preview was not ready",
          };
          if (preview.ok && camera.ok)
          {
            session.ensure_time(5000);
            screenshot = await run.tool(
              "mesh_doctor_screenshot",
              { path: `asset_${session.root_id}_final.png`, width: 768, height: 768 },
              focused_command_timeout(context, 10000),
            );
            if (screenshot.ok && screenshot.path && screenshot.ready !== true)
            {
              screenshot.ready = await wait_for_screenshot(screenshot.path, focused_command_timeout(context, 12000));
            }
          }
          session.visual_review_seen =
            preview.ok === true && camera.ok === true && screenshot.ok === true && screenshot.ready === true;
          if (session.visual_review_seen)
          {
            context.mark_visual_review?.();
          }
          return {
            ...saved,
            game_ready,
            registration,
            visual_review: { preview, camera, screenshot },
            path: asset_type === "mesh" ? revision_mesh_path : saved.path ?? prefab_path,
          };
        }
        finally
        {
          context.restoring_asset_state = true;
          try
          {
            if (root_state_changed)
            {
              const restored = await run.tool(
                "entity_update",
                { id: session.root_id, active: false, transient: true },
                focused_command_timeout(context, 5000),
              );
              if (!restored?.ok)
              {
                throw new Error(restored?.error ?? "asset root state was not restored");
              }
            }
          }
          catch (error)
          {
            run.event("stage_note", { text: `asset root restoration failed: ${error.message}` });
          }
          finally
          {
            context.restoring_asset_state = false;
            context.finalizing_asset = false;
          }
        }
      },
    );
  }
}
