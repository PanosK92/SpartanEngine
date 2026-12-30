/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/
#pragma once
#include "car_physics_mesh_view.h"

namespace spartan
{
    // Scalar models have no housing transforms or CAD geometry. Their cutaway
    // packaging comes from the per-car catalogue or XML; estimated mounts are labelled.
    // Dimensions supplied by the preset and every
    // animated degree of freedom below come from the simulation. These entities
    // are render-only and must never add mass, collision or forces to the solver.
    inline void CarPhysicsMeshView::draw_systems(Entity* root, Entity* vehicle, CarPhysics& physics, ::car::Simulation& sim)
    {
        const auto& p = sim.get_spec();
        const auto& cfg = sim.get_config();
        const auto& layout = p.packaging;
        auto vec = [](const float* v) { return Vector3(v[0], v[1], v[2]); };
        auto frame = [&](const ::car::component_packaging& c) { return Quaternion::FromRotation(Vector3::Forward, vec(c.axis)); };
        auto mounted = [&](const ::car::component_packaging& c, const Vector3& offset) { return vec(c.position) + frame(c) * offset; };
        const auto& phases = sim.get_visual_rotations();
        const auto& mb = sim.get_multibody_state();
        const Quaternion chassis_rotation = vehicle->GetRotation();
        const Vector3 chassis_position = vehicle->GetPosition();
        auto world = [&](const Vector3& v) { return chassis_position + chassis_rotation * v; };
        auto local_actor = [&](const physx::PxVec3& v)
        {
            return chassis_rotation.Conjugate() * (physics.TransformVehiclePointToRender(PhysicsWorld::ToWorldPosition(vector(v))) - chassis_position);
        };
        auto wheel_center = [&](int i)
        {
            if (mb.corners[i].wheel_body)
                return local_actor(mb.corners[i].wheel_body->getGlobalPose().p);
            if (Entity* wheel = physics.GetWheelEntity(static_cast<WheelIndex>(i)))
                return chassis_rotation.Conjugate() * (wheel->GetPosition() - chassis_position);
            return Vector3((i % 2 == 0 ? -0.5f : 0.5f) * (i < 2 ? cfg.track_front : cfg.track_rear),
                -cfg.wheel_radius_for(i), (i < 2 ? 0.5f : -0.5f) * cfg.wheelbase);
        };
        auto spin = [](const Vector3& axis, float angle)
        {
            return Quaternion::FromRotation(Vector3::Right, axis) * Quaternion::FromAxisAngle(Vector3::Right, angle);
        };
        // Unit parts share geometry across every system and every frame. Cylinders,
        // rings and gears run along X and have length 1, radius 1; boxes have size 1.
        auto build_unit_part = [](const std::string& kind, int teeth) -> std::shared_ptr<Mesh>
        {
            if (kind == "box")
            {
                return shape_mesh(physx::PxBoxGeometry(0.5f, 0.5f, 0.5f));
            }
            Geometry g;
            if (kind == "gear")
            {
                // Outside and root diameters follow a common tooth module.
                const int segments = teeth * 4;
                const float root_radius = (teeth-2.5f)/(teeth+2.0f);
                for (int i = 0; i < segments; ++i)
                {
                    const float a = static_cast<float>(i) * math::pi * 2 / segments;
                    const float b = static_cast<float>(i + 1) * math::pi * 2 / segments;
                    auto radius = [root_radius](int j) { return (j % 4 == 1 || j % 4 == 2) ? 1.0f : root_radius; };
                    auto v = [](float x, float r, float angle) { return Vector3(x, r * cosf(angle), r * sinf(angle)); };
                    const float ra = radius(i), rb = radius(i + 1);
                    const float xs[] = {-0.5f,-0.38f,0.38f,0.5f};
                    const float bevel[] = {0.99f,1.0f,1.0f,0.99f};
                    for (int k = 0; k < 3; ++k)
                    {
                        const auto v0 = v(xs[k], ra * bevel[k], a), v1 = v(xs[k], rb * bevel[k], b);
                        const auto v2 = v(xs[k+1], ra * bevel[k+1], a), v3 = v(xs[k+1], rb * bevel[k+1], b);
                        g.triangle(v0,v1,v2); g.triangle(v2,v1,v3);
                    }
                    for (int side : {-1,1})
                    {
                        const float x = static_cast<float>(side) * 0.5f;
                        const auto ia = v(x,0.24f,a), ib = v(x,0.24f,b);
                        const auto oa = v(x,ra*0.99f,a), ob = v(x,rb*0.99f,b);
                        if (side > 0) { g.triangle(ia,oa,ob); g.triangle(ia,ob,ib); }
                        else { g.triangle(ia,ob,oa); g.triangle(ia,ib,ob); }
                    }
                }
                g.lathe({{0.5f,0.24f},{-0.5f,0.24f}}, segments);
            }
            else if (kind == "piston")
            {
                // Crown, recessed ring lands and a hollow skirt.
                g.lathe({{-0.50f,0.80f},{-0.50f,0.95f},{-0.46f,0.99f},{-0.06f,1.0f},
                    {0.02f,0.985f},{0.02f,0.90f},{0.14f,0.90f},{0.14f,0.985f},{0.24f,0.985f},
                    {0.24f,0.90f},{0.34f,0.90f},{0.34f,0.985f},{0.46f,0.985f},{0.50f,0.95f},
                    {0.50f,0.72f},{0.44f,0.63f},{0.44f,0.0f},{0.25f,0.0f},{0.25f,0.80f},{-0.50f,0.80f}},48);
            }
            else if (kind == "bell")
            {
                g.lathe({{-0.5f,0.62f},{-0.5f,0.75f},{0.14f,0.75f},{0.32f,0.83f},{0.40f,0.98f},
                    {0.46f,1.0f},{0.5f,0.95f},{0.5f,0.84f},{0.38f,0.72f},{0.14f,0.62f},{-0.5f,0.62f}},48);
            }
            else if (kind == "volute")
            {
                g.lathe({{-0.5f,0.52f},{-0.49f,0.77f},{-0.38f,0.91f},{-0.18f,0.99f},{0.13f,1.0f},
                    {0.38f,0.93f},{0.5f,0.78f},{0.5f,0.53f},{0.35f,0.46f},{-0.34f,0.46f},{-0.5f,0.52f}},64);
            }
            else if (kind == "impeller")
            {
                g.lathe({{-0.5f,0.0f},{-0.5f,0.09f},{-0.38f,0.21f},{0.26f,0.30f},{0.42f,1.0f},
                    {0.5f,1.0f},{0.5f,0.0f}},32);
                for (int blade = 0; blade < 12; ++blade)
                    g.sector(-0.28f,0.45f,0.20f,0.97f,blade*math::pi/6,0.32f,0.068f,0.023f);
            }
            else if (kind == "carrier")
            {
                for (float side : {-1.0f,1.0f})
                {
                    const float x = side * 0.41f;
                    g.lathe({{x-0.09f,0.25f},{x-0.09f,0.87f},{x-0.06f,0.95f},{x+0.06f,0.95f},
                        {x+0.09f,0.87f},{x+0.09f,0.25f},{x-0.09f,0.25f}},48);
                }
                for (int rib = 0; rib < 4; ++rib)
                    g.sector(-0.36f,0.36f,0.78f,0.94f,rib*math::pi/2,0,0.20f,0.20f);
                g.fasteners(8,0.74f,0.075f,0.49f,0.55f);
            }
            else if (kind == "ring")
            {
                g.lathe({{-0.5f,0.78f},{-0.5f,0.94f},{-0.40f,1.0f},{0.40f,1.0f},{0.5f,0.94f},{0.5f,0.78f},{-0.5f,0.78f}}, 96);
            }
            else
            {
                g.lathe({{-0.5f,0.0f},{-0.5f,0.92f},{-0.42f,1.0f},{0.42f,1.0f},{0.5f,0.92f},{0.5f,0.0f}}, 96);
            }
            return g.finish();
        };
        auto part = [&](const std::string& name, const std::string& kind, const Vector3& center,
            const Quaternion& orientation, const Vector3& size, const std::shared_ptr<Material>& finish, int teeth = 32)
        {
            if (!root)
            {
                // A sparse wire cutaway uses the same moving parts. Omit small
                // fasteners, decorative ribs and individual valve train details.
                const auto q = chassis_rotation * orientation;
                const auto c = world(center);
                const auto x = q * Vector3::Right * (size.x*0.5f);
                const auto y = q * Vector3::Up * size.y;
                const auto z = q * Vector3::Forward * size.z;
                const Color color = kind == "gear" ? Color(0.36f,0.90f,1.0f,1) :
                    kind == "piston" ? Color(1,0.55f,0.14f,1) : Color(0.78f,0.84f,0.95f,1);
                auto line = [&](const Vector3& a, const Vector3& b) { Renderer::DrawLine(a,b,color,color); };
                if (kind == "box")
                {
                    if (size.x < 0.01f && size.z < 0.01f)
                    {
                        if (name.ends_with(" rod web")) line(c-y*0.5f,c+y*0.5f);
                        return;
                    }
                    for (float s : {-0.5f,0.5f})
                    for (float t : {-0.5f,0.5f})
                    {
                        line(c+y*s+z*t-x,c+y*s+z*t+x);
                        line(c+x*(2*s)+z*t-y*0.5f,c+x*(2*s)+z*t+y*0.5f);
                        line(c+x*(2*s)+y*t-z*0.5f,c+x*(2*s)+y*t+z*0.5f);
                    }
                    return;
                }
                if (size.y < 0.024f && kind != "gear")
                {
                    if (size.x > 0.055f || size.y >= 0.013f) line(c-x,c+x);
                    return;
                }
                if (size.x < 0.006f) return;
                for (int i = 0; i < 16; ++i)
                {
                    const float a = i * math::pi/8, b = (i+1)*math::pi/8;
                    const auto from = c+y*cosf(a)+z*sinf(a), to = c+y*cosf(b)+z*sinf(b);
                    line(from-x,to-x);
                    line(from+x,to+x);
                    if (i%4 == 0) line(from-x,from+x);
                }
                if (kind == "gear") line(c+x,c+x+y);
                return;
            }
            draw(root, name, "system/" + kind + (kind == "gear" ? std::to_string(teeth) : ""), world(center), chassis_rotation * orientation, size, finish, [&]
            {
                return build_unit_part(kind, teeth);
            });
        };
        auto box = [&](const std::string& name, const Vector3& center, const Vector3& size, const std::shared_ptr<Material>& finish)
        { part(name,"box",center,Quaternion::Identity,size,finish); };
        auto link = [&](const std::string& name, const Vector3& a, const Vector3& b, float radius, const std::shared_ptr<Material>& finish, float angle = 0.0f)
        {
            const float length = (b-a).Length();
            if (length > 0.0001f) part(name,"cylinder",(a+b)*0.5f,spin((b-a)/length,angle),Vector3(length,radius,radius),finish);
        };
        auto disc = [&](const std::string& name, const std::string& kind, const Vector3& center, const Vector3& axis,
            float thickness, float radius, float angle, const std::shared_ptr<Material>& finish)
        { part(name,kind,center,spin(axis,angle),Vector3(thickness,radius,radius),finish); };

        // Estimate the column packaging from the fixed rack centre. The
        // two witness marks rotate with the solved pinion and handwheel.
        if (mb.rack && mb.rack_joint && sim.get_body() && mb.column.pinion_radius > 0)
        {
            const auto pose = sim.get_body()->getGlobalPose();
            auto mount = pose.transformInv(mb.rack->getGlobalPose().p);
            mount.x = -0.16f * cfg.track_front;
            const Vector3 origin = local_actor(pose.transform(mount));
            auto direction = [&](const physx::PxVec3& v)
            {
                return (local_actor(pose.transform(mount + v)) - origin).Normalized();
            };
            const Vector3 axis = direction(physx::PxVec3(0, 0.8f, -0.6f));
            const Vector3 normal = direction(physx::PxVec3(0, 0.6f, 0.8f));
            const float radius = mb.column.pinion_radius;
            const Vector3 base = origin - normal * (0.025f + radius);
            const float sign = mb.rack_direction * ::car::Simulation::handwheel_lock_rad;
            const float lower = sign * sim.get_rack_fraction();
            const float upper = sign * sim.get_handwheel_fraction();
            const std::string name = "Steering / estimated column ";
            disc(name+"pinion","gear",base,axis,0.025f,radius,lower,alloy);
            link(name+"output shaft",base,base+axis*0.09f,0.007f,steel);
            link(name+"torsion bar",base+axis*0.09f,base+axis*0.19f,0.003f,copper);
            link(name+"input shaft",base+axis*0.19f,base+axis*0.32f,0.009f,steel);
            for (int i = 0; i < 2; ++i)
            {
                const Vector3 at = base + axis * (i ? 0.19f : 0.09f);
                const float angle = i ? upper : lower;
                const std::string end = name + (i ? "input " : "output ");
                disc(end+"collar","cylinder",at,axis,0.016f,0.019f,angle,alloy);
                const auto q = spin(axis,angle);
                part(end+"mark","box",at + q * Vector3(0,0.02f,0),q,Vector3(0.016f,0.003f,0.004f),brake);
            }
        }

        Vector3 crank(p.engine_crank_axis_x,p.engine_crank_axis_y,p.engine_crank_axis_z);
        if (crank.LengthSquared() < 0.0001f) crank = Vector3::Right;
        crank.Normalize();
        Vector3 up = Vector3::Up - crank * Vector3::Dot(Vector3::Up,crank);
        if (up.LengthSquared() < 0.0001f) up = Vector3::Forward;
        up.Normalize();
        const Vector3 across = Vector3::Cross(crank,up).Normalized();
        const int cylinders = std::clamp(p.engine_sound_cylinders,1,::car::max_engine_cylinders);
        const int banks = std::clamp(p.engine_sound_banks,1,2);
        const float bore = p.engine_bore_mm > 0 ? p.engine_bore_mm * 0.001f : 0.086f;
        const float stroke = p.engine_stroke_mm > 0 ? p.engine_stroke_mm * 0.001f : 0.086f;
        const float pitch = bore * 1.22f;
        const int rows = (cylinders + banks - 1) / banks;
        const float engine_length = static_cast<float>(rows) * pitch;
        const Vector3 engine = vec(layout.engine.position);
        const float bank_angle = (p.engine_bank_angle_deg > 0 ? p.engine_bank_angle_deg : cylinders == 12 ? 60.0f : 90.0f) * math::deg_to_rad;
        const float crank_angle = phases.combustion_cycle;
        link("Engine / crankshaft",engine-crank*engine_length*0.6f,engine+crank*engine_length*0.6f,0.022f,chrome,crank_angle);
        // Open crankcase rails preserve visibility of the individual cylinders.
        for (int side : {-1,1})
        {
            const Vector3 offset = across * (static_cast<float>(side) * bore * 0.85f) - up*0.035f;
            link("Engine / crankcase rail " + std::to_string(side),engine+offset-crank*engine_length*0.55f,
                engine+offset+crank*engine_length*0.55f,0.025f,alloy);
        }
        int bank_rows[2] = {};
        for (int cylinder = 0; cylinder < cylinders; ++cylinder)
        {
            const int bank = banks == 1 ? 0 : std::clamp(static_cast<int>(p.engine_cylinder_bank[cylinder]),0,1);
            const float bank_rotation = banks == 1 ? 0 : (bank == 0 ? -0.5f : 0.5f) * bank_angle;
            const Vector3 direction = Quaternion::FromAxisAngle(crank,bank_rotation) * up;
            const Vector3 side = Vector3::Cross(crank,direction).Normalized();
            // Stagger the banks so the two big ends have distinct journals.
            const float stagger = banks == 1 ? 0.0f : (bank - 0.5f) * bore * 0.32f;
            const Vector3 base = engine + crank * ((static_cast<float>(bank_rows[bank]++) - (rows-1)*0.5f)*pitch + stagger);
            float firing_phase = 0;
            for (int firing = 0; firing < cylinders; ++firing)
            {
                if (static_cast<int>(p.engine_firing_order[firing]) == cylinder) break;
                firing_phase += p.engine_firing_intervals_deg[firing] > 0 ? p.engine_firing_intervals_deg[firing] * math::deg_to_rad : 4*math::pi/static_cast<float>(cylinders);
            }
            const float phase = crank_angle - firing_phase;
            const float throw_radius = stroke*0.5f, rod_length = stroke*1.7f;
            const Vector3 pin = base + direction*(cosf(phase)*throw_radius) + side*(sinf(phase)*throw_radius);
            const float travel = cosf(phase)*throw_radius + sqrtf(std::max(rod_length*rod_length-throw_radius*throw_radius*sinf(phase)*sinf(phase),0.0f));
            const Vector3 piston = base + direction*travel;
            const std::string name = "Engine / cylinder " + std::to_string(cylinder+1);
            const auto rod = (piston-pin).Normalized();
            Quaternion rod_frame;
            rod_frame.FromAxes(crank,rod,Vector3::Cross(crank,rod));
            const auto middle = (pin+piston)*0.5f;
            part(name+" rod web","box",middle,rod_frame,Vector3(0.006f,rod_length,bore*0.19f),steel);
            for (float sign : {-1.0f,1.0f})
                part(name+(sign < 0 ? " rod flank A" : " rod flank B"),"box",
                    middle+Vector3::Cross(crank,rod)*(sign*bore*0.095f),rod_frame,Vector3(bore*0.17f,rod_length,0.004f),alloy);
            disc(name+" big end","ring",pin,crank,bore*0.21f,bore*0.29f,phase,alloy);
            disc(name+" crankpin","cylinder",pin,crank,bore*0.32f,bore*0.23f,phase,chrome);
            disc(name+" gudgeon pin","cylinder",piston,crank,bore*0.97f,bore*0.11f,phase,chrome);
            const auto web = base + crank*((bank == 0 ? -1.f : 1.f)*bore*0.155f);
            link(name+" crank web",web-(pin-base)*0.8f,web+(pin-base),bore*0.16f,steel);
            disc(name+" counterweight","cylinder",web-(pin-base)*0.66f,crank,bore*0.12f,bore*0.34f,phase,steel);
            disc(name+" piston","piston",piston,direction,bore*0.45f,bore*0.48f,0,alloy);
            for (int ring = 0; ring < 2; ++ring)
                disc(name+" piston ring "+std::to_string(ring),"ring",piston+direction*(bore*(0.13f-static_cast<float>(ring)*0.09f)),direction,0.003f,bore*0.49f,0,chrome);
            // An open liner frame, not an opaque block that hides piston travel.
            for (int rib : {-1,1})
                link(name+" liner cutaway "+std::to_string(rib),base+side*(static_cast<float>(rib)*bore*0.54f),
                    base+direction*(rod_length+stroke)+side*(static_cast<float>(rib)*bore*0.54f),0.006f,alloy);
            const Vector3 head = base + direction*(rod_length+stroke);
            disc(name+" cylinder head","ring",head,direction,0.025f,bore*0.64f,0,alloy);
            const int valves = std::clamp(p.valves_per_cylinder,2,5);
            const auto inward = side * (bank == 0 ? 1.f : -1.f);
            for (int valve = 0; valve < valves; ++valve)
            {
                const int intakes = (valves+1)/2;
                const bool intake = valve < intakes;
                const int row = intake ? valve : valve-intakes;
                const int count = intake ? intakes : valves-intakes;
                const float offset = (row-(count-1)*0.5f)*bore*0.61f/count;
                const auto bank_side = inward*(intake ? 1.0f : -1.0f);
                const float duration = std::clamp(p.intake_valve_duration_deg,90.0f,360.0f)*math::deg_to_rad;
                // Firing TDC is zero. Centre exhaust and intake events on
                // their respective strokes. Exhaust duration is estimated.
                const float error = remainderf(phase-(intake ? 2.5f : 1.5f)*math::pi,4*math::pi);
                const float lift = fabsf(error) < duration*0.5f ? (1+cosf(error*2*math::pi/duration))*bore*0.05f : 0;
                const Vector3 seat = head+crank*offset+bank_side*(bore*0.225f)-direction*lift;
                const auto top = seat+direction*0.045f;
                const auto label = name+" valve "+std::to_string(valve);
                const bool pushrod = p.camshafts_per_bank == 0;
                const auto cam = pushrod ? base+up*(stroke*0.92f) :
                    head+direction*0.055f+(p.camshafts_per_bank > 1 ? bank_side*bore*0.225f : Vector3::Zero);
                const float station = p.camshafts_per_bank > 1 ? offset : (valve-(valves-1)*0.5f)*bore*0.16f;
                const auto lobe = cam+crank*station;
                disc(label+" cam lobe","cylinder",lobe-Quaternion::FromAxisAngle(crank,error*0.5f)*direction*(0.05f*bore),
                    crank,bore*0.12f,0.014f,0,steel);
                if (p.camshafts_per_bank < 2)
                {
                    const auto rocker = top+bank_side*bore*0.17f;
                    link(label+" rocker",top,pushrod ? rocker : lobe,0.004f,steel);
                    if (pushrod) link(label+" pushrod",lobe,rocker,0.003f,chrome);
                }
                link(name+" valve stem "+std::to_string(valve),seat,seat+direction*0.045f,0.003f,chrome);
                disc(name+" valve "+std::to_string(valve),"cylinder",seat,direction,0.004f,bore*0.13f,0,intake ? alloy : brake);
            }
            link(name+" spark plug",head,head+direction*0.04f,0.006f,chrome);
            // The intake faces the valley, including on a flat engine.
            const Vector3 intake = head+inward*bore*0.85f+up*0.05f;
            const Vector3 port = head+inward*bore*0.48f;
            const auto throat = (intake-port).Normalized();
            disc(name+" intake runner","bell",(port+intake)*0.5f,throat,(intake-port).Length(),bore*0.29f,0,alloy);
            const auto butterfly = Quaternion::FromAxisAngle(crank,sim.get_throttle()*math::pi*0.5f)*throat;
            disc(name+" throttle plate","cylinder",intake-throat*0.018f,butterfly,0.002f,bore*0.17f,0,copper);
            const auto bend = head-inward*bore*1.10f-up*0.035f;
            link(name+" exhaust primary",head-inward*bore*0.5f,bend,0.018f,brake);
            const auto collector = engine+direction*(rod_length+stroke)-inward*bore*1.32f-up*0.10f;
            link(name+" exhaust branch",bend,collector+crank*Vector3::Dot(base-engine,crank),0.018f,brake);
        }
        for (int bank = 0; bank < banks; ++bank)
        {
            const Vector3 direction = Quaternion::FromAxisAngle(crank,banks == 1 ? 0 : (bank == 0 ? -0.5f : 0.5f)*bank_angle)*up;
            const Vector3 side = Vector3::Cross(crank,direction).Normalized();
            const Vector3 inward = side * (bank == 0 ? 1.f : -1.f);
            const auto collector = engine+direction*(stroke*2.7f)-inward*bore*1.32f-up*0.10f;
            link("Engine / collector "+std::to_string(bank),collector-crank*engine_length*0.53f,
                collector+crank*engine_length*0.53f,0.028f,brake);
            if (p.camshafts_per_bank == 0 && bank != 0) continue;
            const int cam_count = std::max(p.camshafts_per_bank,1);
            for (int cam = 0; cam < cam_count; ++cam)
            {
                const Vector3 center = p.camshafts_per_bank == 0 ? engine+up*(stroke*0.92f) :
                    engine+direction*(stroke*2.7f+0.055f)+side*((cam-(cam_count-1)*0.5f)*bore*0.45f);
                const std::string name = "Engine / bank "+std::to_string(bank)+" cam "+std::to_string(cam);
                link(name,center-crank*engine_length*0.55f,center+crank*engine_length*0.55f,0.012f,chrome,crank_angle*0.5f);
                disc(name+" timing sprocket","gear",center-crank*engine_length*0.58f,crank,0.012f,0.045f,crank_angle*0.5f,steel);
            }
        }

        const Vector3 output_direction = crank * layout.engine_output_side;
        const Vector3 flywheel = engine+output_direction*(engine_length*0.6f+0.035f);
        disc("Clutch / flywheel","gear",flywheel,crank,0.025f,0.12f,crank_angle,steel);
        const Vector3 clutch_center = flywheel+output_direction*(0.035f+(1-sim.get_clutch())*0.035f);
        disc("Clutch / driven friction plate","cylinder",clutch_center,crank,0.012f,0.105f,phases.gearbox_input,brake);
        disc("Clutch / pressure plate","ring",clutch_center+output_direction*0.02f,crank,0.012f,0.12f,crank_angle,chrome);
        const Vector3 starter = flywheel-up*0.13f;
        disc("Engine / starter motor","cylinder",starter,crank,0.14f,0.045f,0,steel);
        disc("Engine / starter pinion","gear",starter+crank*0.08f,crank,0.016f,0.025f,sim.get_starter_engaged() ? crank_angle*5 : 0,chrome);

        const int gear_count = std::clamp(p.gear_count,2,::car::max_gears);
        const float gearbox_length = layout.gearbox.size[2];
        const float gear_pitch = gearbox_length * 0.80f / gear_count;
        const float shaft_spacing = layout.gearbox.size[0] * 0.44f;
        const Vector3 gearbox = vec(layout.gearbox.position);
        const Vector3 gear_axis = vec(layout.gearbox.axis);
        const Vector3 gear_right = frame(layout.gearbox) * Vector3::Right;
        // Gears on a shared pinion rotate one output shaft. Place additional
        // shafts around the input at the same pitch distance.
        int shaft[::car::max_gears] = {}, representative[::car::max_gears] = {};
        int count = 0;
        for (int gear = 0; gear < gear_count; ++gear)
        {
            int slot = 0;
            while (slot < count && p.pinion_ratio(representative[slot]) != p.pinion_ratio(gear)) ++slot;
            if (slot == count) representative[count++] = gear;
            shaft[gear] = slot;
        }
        const Vector3 input = count == 1 ? gearbox-gear_right*(shaft_spacing*0.5f) : gearbox;
        auto output_at = [&](int gear)
        {
            const float angle = 2 * math::pi * shaft[gear] / count;
            return input + Quaternion::FromAxisAngle(gear_axis, angle) * gear_right * shaft_spacing;
        };
        auto output_angle = [&](int gear)
        {
            return phases.gearbox_outputs[gear] - sim.get_driveshaft_twist() * p.output_ratio(gear);
        };
        link("Gearbox / input connection",clutch_center,input-gear_axis*gearbox_length*0.5f,0.025f,chrome,phases.gearbox_input);
        link("Gearbox / input shaft",input-gear_axis*gearbox_length*0.55f,input+gear_axis*gearbox_length*0.55f,0.018f,chrome,phases.gearbox_input);
        const int selected = std::clamp(sim.get_current_gear(),0,gear_count-1);
        for (int slot = 0; slot < count; ++slot)
        {
            const int gear = representative[slot];
            const Vector3 center = output_at(gear);
            const Vector3 end = gear_axis * (gearbox_length*0.55f);
            link("Gearbox / output shaft "+std::to_string(slot+1),center-end,center+end,0.02f,chrome,output_angle(gear));
        }
        const Vector3 output = output_at(selected);
        part("Gearbox / cutaway sump","box",mounted(layout.gearbox,Vector3(0,-layout.gearbox.size[1]*0.5f,0)),frame(layout.gearbox),Vector3(layout.gearbox.size[0],0.025f,gearbox_length),alloy);
        for (int gear = 0; gear < gear_count; ++gear)
        {
            const float ratio = fabsf(p.gear_ratios[gear]);
            if (ratio < 0.001f) continue;
            // Estimate whole tooth counts from this ratio and centre distance.
            // Keep the angular velocities from the driveline even if the ratio
            // printed in the specification is rounded.
            const int small = std::clamp(static_cast<int>(roundf(2*shaft_spacing/(0.0035f*(1+std::max(ratio,1/ratio))))),12,48);
            const int ni = ratio >= 1 ? small : std::clamp(static_cast<int>(roundf(small/ratio)),12,128);
            const int no = ratio <= 1 ? small : std::clamp(static_cast<int>(roundf(small*ratio)),12,128);
            const float module = 2*shaft_spacing/(ni+no);
            const auto reference = spin(gear_axis,0).Conjugate()*(output_at(gear)-input);
            const float contact = atan2f(reference.z,reference.y);
            const float z = (static_cast<float>(gear)-(gear_count-1)*0.5f)*gear_pitch;
            const auto finish = gear == selected && !sim.get_is_shifting() ? spring : alloy;
            const std::string key = "Gearbox / gear "+std::to_string(gear);
            auto wheel = [&](const std::string& label, Vector3 center, int teeth, float phase)
            {
                const float radius = module*(teeth+2)*0.5f;
                part(key+label,"gear",center+gear_axis*z,spin(gear_axis,phase),
                    Vector3(gear_pitch*0.4f,radius,radius),finish,teeth);
            };
            wheel(" input",input,ni,contact-0.75f*math::pi/ni+phases.gearbox_input);
            wheel(" output",output_at(gear),no,contact+math::pi+0.25f*math::pi/no-phases.gearbox_gears[gear]);
        }
        disc("Gearbox / synchronizer selector","ring",output+gear_axis*((selected-(gear_count-1)*0.5f)*gear_pitch+0.025f),
            gear_axis,0.018f,0.035f,output_angle(selected),copper);

        const Vector3 shaft_start = output+gear_axis*gearbox_length*0.5f;
        // The driveshafts start at the solved gearbox output on the centre line. A gear pair and a
        // shaft along the gearbox reach it, so an offset or transverse gearbox never slants them.
        const Vector3 coupling = mb.driveline.gearbox_output ? local_actor(mb.driveline.gearbox_output->getGlobalPose().p) :
            Vector3(0,(wheel_center(0).y+wheel_center(2).y)*0.5f,gearbox.z);
        const float transfer_offset = std::clamp(Vector3::Dot(coupling-gearbox,gear_axis),-gearbox_length*0.5f,gearbox_length*0.5f);
        const Vector3 transfer_driver = output+gear_axis*transfer_offset;
        const Vector3 transfer_driven = coupling-gear_axis*Vector3::Dot(coupling-transfer_driver,gear_axis);
        const float transfer_spacing = (transfer_driven-transfer_driver).Length();
        const float transfer_angle = phases.pinions[selected] + sim.get_driveshaft_twist()*p.pinion_ratio(selected);
        if (transfer_spacing > 0.03f)
        {
            const float driver = transfer_spacing / (1 + p.transfer_ratio);
            disc("Transfer / driver","gear",transfer_driver,gear_axis,gear_pitch*0.4f,driver,output_angle(selected),alloy);
            disc("Transfer / driven","gear",transfer_driven,gear_axis,gear_pitch*0.4f,transfer_spacing-driver,transfer_angle,steel);
        }
        link("Transfer / output shaft",transfer_driven,coupling,0.02f,chrome,Vector3::Dot(coupling-transfer_driven,gear_axis) < 0 ? -transfer_angle : transfer_angle);
        for (int axle = 0; axle < 2; ++axle)
        {
            if ((axle == 0 && p.drivetrain_type == 0) || (axle == 1 && p.drivetrain_type == 1)) continue;
            const int left = axle*2, right = left+1;
            const Vector3 a = wheel_center(left);
            const Vector3 b = wheel_center(right);
            const int slot = axle == 1 && p.drivetrain_type == 2 ? 1 : 0;
            const auto* differential = slot < mb.driveline.differential_count ? mb.driveline.differential[slot] : nullptr;
            const Vector3 diff = differential ? local_actor(differential->getGlobalPose().p) : (a+b)*0.5f;
            const std::string name = axle == 0 ? "Front differential" : "Rear differential";
            // Both axles turn the same way about the forward axis, as the solved shafts do.
            const float way = diff.z < coupling.z ? -1.0f : 1.0f;
            const float pinion = way*phases.pinions[selected];
            const float twist = way*sim.get_driveshaft_twist()*p.pinion_ratio(selected);
            link(name+" / torsion driveshaft",coupling,diff,0.035f,chrome,pinion);
            // A narrow witness stripe makes the scalar shaft's torsional deflection visible.
            const Vector3 axis = (diff-coupling).Normalized();
            Vector3 radial = Vector3::Cross(axis,Vector3::Up);
            if (radial.LengthSquared() < 0.0001f) radial = Vector3::Right;
            radial.Normalize();
            for (int segment = 0; segment < 12; ++segment)
            {
                const float t0 = static_cast<float>(segment)/12, t1 = static_cast<float>(segment+1)/12;
                const Vector3 r0 = Quaternion::FromAxisAngle(axis,pinion+twist*(1-t0))*radial*0.036f;
                const Vector3 r1 = Quaternion::FromAxisAngle(axis,pinion+twist*(1-t1))*radial*0.036f;
                link(name+" / shaft witness "+std::to_string(segment),coupling+(diff-coupling)*t0+r0,coupling+(diff-coupling)*t1+r1,0.002f,copper);
            }
            const float carrier = (sim.get_wheel_rotation(left)+sim.get_wheel_rotation(right))*0.5f;
            disc(name+" / open carrier","carrier",diff,Vector3::Right,0.18f,0.098f,carrier,steel);
            disc(name+" / crown wheel","gear",diff-Vector3(0.088f,0,0),Vector3::Right,0.028f,0.13f,carrier,alloy);
            disc(name+" / pinion","gear",diff+Vector3(0,-0.06f,-0.10f*way),Vector3::Forward,0.05f,0.05f,carrier*p.pinion_ratio(selected),steel);
            disc(name+" / left side gear","gear",diff-Vector3(0.05f,0,0),Vector3::Right,0.025f,0.065f,sim.get_wheel_rotation(left),chrome);
            disc(name+" / right side gear","gear",diff+Vector3(0.05f,0,0),Vector3::Right,0.025f,0.065f,sim.get_wheel_rotation(right),chrome);
            if (p.diff_type != 0)
                disc(name+" / locking clutch pack","ring",diff,Vector3::Right,0.075f,0.077f,carrier,brake);
        }

        if (p.electric_enabled)
        {
            const Vector3 motor = vec(layout.motor.position);
            const Vector3 motor_axis = vec(layout.motor.axis);
            const float motor_radius = std::min(layout.motor.size[0],layout.motor.size[1])*0.5f;
            const float motor_length = layout.motor.size[2];
            disc("Electric motor / stator cutaway","ring",motor,motor_axis,motor_length,motor_radius,0,alloy);
            disc("Electric motor / rotor","cylinder",motor,motor_axis,motor_length*1.05f,motor_radius*0.62f,phases.motor,steel);
            const int poles = std::clamp(p.electric_motor_pole_pairs*2,2,32);
            for (int pole = 0; pole < poles; ++pole)
            {
                const float angle = static_cast<float>(pole)*2*math::pi/static_cast<float>(poles);
                const Vector3 offset = frame(layout.motor) * Vector3(cosf(angle)*motor_radius*0.81f,sinf(angle)*motor_radius*0.81f,0);
                disc("Electric motor / winding "+std::to_string(pole),"ring",motor+offset,motor_axis,motor_length*1.05f,motor_radius*0.17f,0,copper);
                const Vector3 magnet = Quaternion::FromAxisAngle(motor_axis,phases.motor)*offset*0.7f;
                disc("Electric motor / rotor pole "+std::to_string(pole),"cylinder",motor+magnet,motor_axis,motor_length*1.06f,motor_radius*0.11f,phases.motor,chrome);
            }
            link("Electric motor / gearbox connection",motor-motor_axis*motor_length*0.5f,shaft_start,0.028f,steel,phases.motor);
            const Vector3 battery = vec(layout.battery.position), inverter = vec(layout.inverter.position);
            const Vector3 pack_size = vec(layout.battery.size), inverter_size = vec(layout.inverter.size);
            auto package_box = [&](const std::string& name, const ::car::component_packaging& c,
                const Vector3& offset, const Vector3& size, const std::shared_ptr<Material>& finish)
            { part(name,"box",mounted(c,offset),frame(c),size,finish); };
            package_box("Battery / open enclosure",layout.battery,Vector3(0,-pack_size.y*0.5f,0),Vector3(pack_size.x,0.012f,pack_size.z),steel);
            const float soc = std::clamp(sim.get_hybrid_state().energy_j/std::max(p.battery_capacity_kwh*3600000.0f,1.0f),0.0f,1.0f);
            if (charge)
            {
                charge->SetPropertyRuntime(MaterialProperty::EmissiveIntensity,0.05f+soc*0.45f);
                charge->SetPropertyRuntime(MaterialProperty::EmissiveColorG,0.5f);
            }
            const Vector3 module_size(pack_size.x/3*0.88f,pack_size.y*0.7f,pack_size.z/4*0.88f);
            for (int cell = 0; cell < 12; ++cell)
            {
                const Vector3 offset((static_cast<float>(cell%3)-1)*pack_size.x/3,0,(static_cast<float>(cell/3)-1.5f)*pack_size.z/4);
                package_box("Battery / module "+std::to_string(cell),layout.battery,offset,module_size,alloy);
                package_box("Battery / charge bar "+std::to_string(cell),layout.battery,offset+Vector3((soc-1)*module_size.x*0.4f,pack_size.y*0.4f,0),Vector3(std::max(soc*module_size.x*0.8f,0.001f),0.006f,module_size.z*0.7f),charge);
            }
            package_box("Electric motor / inverter",layout.inverter,Vector3::Zero,inverter_size,alloy);
            for (int fin = 0; fin < 9; ++fin)
                package_box("Inverter / cooling fin "+std::to_string(fin),layout.inverter,Vector3((static_cast<float>(fin)-4)*inverter_size.x/10,inverter_size.y*0.6f,0),Vector3(0.006f,inverter_size.y*0.2f,inverter_size.z),chrome);
            link("High voltage / battery to inverter",mounted(layout.battery,Vector3(pack_size.x*0.5f,0,0)),inverter,0.012f,electrical);
            for (int phase = 0; phase < 3; ++phase)
                link("High voltage / motor phase "+std::to_string(phase),mounted(layout.inverter,Vector3(0.04f*phase,0,0)),mounted(layout.motor,Vector3(0.04f*phase,0,0)),0.008f,electrical);
            const float thermal = std::clamp((sim.get_hybrid_state().temperature-p.brake_ambient_temp)/std::max(p.battery_cutoff_temp-p.brake_ambient_temp,1.0f),0.0f,1.0f);
            package_box("Battery / thermal state bar",layout.battery,Vector3(pack_size.x*0.5f+0.02f,0,0),Vector3(0.018f,std::max(pack_size.y*thermal,0.002f),0.06f),spring);
        }

        if (sim.get_turbo_enabled())
        {
            const int count = std::clamp(p.turbo_count,1,4);
            for (int turbo = 0; turbo < count; ++turbo)
            {
                const auto& mounting = layout.boost[turbo];
                const Vector3 center = vec(mounting.position), axis = vec(mounting.axis);
                const float radius = std::min(mounting.size[0],mounting.size[1])*0.5f;
                const bool turbocharged = p.forced_induction == 0;
                const std::string name = std::string(turbocharged ? "Turbo " : "Supercharger ") + std::to_string(turbo+1);
                const float depth = mounting.size[2];
                const auto radial = frame(mounting)*Vector3::Right;
                if (p.forced_induction == 1 || p.forced_induction == 2)
                {
                    // Two counter-rotating rotors with the specified lobe count.
                    // Both blower types use an approximate straight lobe profile.
                    const int lobes = std::clamp(p.supercharger_lobes,2,6);
                    for (int rotor = 0; rotor < 2; ++rotor)
                    {
                        const float sign = rotor ? 1.f : -1.f;
                        const float angle = phases.supercharger*sign + rotor*math::pi/lobes;
                        const auto at = center + radial*(sign*radius*0.44f);
                        const std::string label = name+" rotor "+std::to_string(rotor+1);
                        disc(label+" core","cylinder",at,axis,depth*0.82f,radius*0.29f,angle,steel);
                        disc(label+" timing gear","gear",at-axis*(depth*0.43f),axis,depth*0.12f,radius*0.46f,angle,alloy);
                        for (int lobe = 0; lobe < lobes; ++lobe)
                        {
                            const auto delta = Quaternion::FromAxisAngle(axis,angle+lobe*2*math::pi/lobes)*radial*(radius*0.367f);
                            disc(label+" lobe "+std::to_string(lobe),"cylinder",at+delta,axis,depth*0.78f,radius*0.145f,angle,chrome);
                        }
                    }
                }
                else
                {
                    disc(name+" compressor housing","volute",center,axis,depth*0.4f,radius,0,alloy);
                    // Exhaust boost has no solved shaft angle. Only a belt-driven
                    // impeller has a known speed relative to the crankshaft.
                    disc(name+" impeller","impeller",center,axis,depth*0.35f,radius*0.45f,
                        turbocharged ? 0.0f : phases.supercharger,chrome);
                    if (turbocharged)
                    {
                        disc(name+" turbine housing","volute",center+axis*depth*0.5f,axis,depth*0.4f,radius*0.87f,0,brake);
                        disc(name+" centre bearing","cylinder",center+axis*depth*0.25f,axis,depth*0.3f,radius*0.38f,0,steel);
                        const float boost = std::clamp(sim.get_boost_pressure()/std::max(p.boost_max_pressure,0.01f),0.0f,1.0f);
                        const auto actuator = center+radial*radius;
                        link(name+" wastegate actuator",actuator,actuator+axis*(0.02f+boost*0.04f),0.012f,chrome);
                    }
                }
                if (!turbocharged)
                    disc(name+" drive pulley","ring",center-axis*depth*0.57f,axis,depth*0.15f,radius*0.55f,phases.supercharger,steel);
                const auto outlet = center+frame(mounting)*Vector3(radius*0.8f,radius*0.5f,0);
                link(name+" boost pipe",outlet,engine+up*(stroke*3.2f),0.025f,alloy);
            }
        }
        // Assists have controller state, not separately simulated hydraulic hardware.
        // Explicit status modules avoid implying that their physical internals are solved.
        if (p.abs_enabled || p.tc_enabled || p.yaw_control_enabled)
        {
            const Vector3 ecu = vec(layout.controller.position);
            part("Driver assists / controller","box",ecu,frame(layout.controller),vec(layout.controller.size),steel);
            for (int i = 0; i < 4; ++i)
                box("ABS / wheel channel "+std::to_string(i),ecu+Vector3((static_cast<float>(i)-1.5f)*0.05f,0.04f,0),Vector3(0.03f,0.015f,0.045f),sim.is_abs_active(i) ? spring : alloy);
            box("Traction control / intervention",ecu+Vector3(0.15f,0,0),Vector3(0.03f,0.035f,0.05f),sim.is_tc_active() ? spring : alloy);
        }
        // Force application points are drawn by the skeleton traversal. A lift
        // coefficient alone does not imply a separate physical wing.
        const auto& aero = sim.get_aero_debug();
        if (aero.valid)
        {
            if (p.drs_enabled && p.lift_coeff_rear != 0)
                part("Aerodynamics / rear DRS surface","box",local_actor(aero.rear_aero_pos),Quaternion::FromAxisAngle(Vector3::Right,sim.get_drs_active() ? -0.35f : 0.10f),Vector3(cfg.track_rear*0.7f,0.012f,0.15f),steel);
            if (p.ground_effect_enabled)
                box("Aerodynamics / ground effect surface",Vector3(0,p.underfloor_y,0),Vector3(0.25f,0.012f,cfg.wheelbase*0.5f),steel);
        }
    }
}
