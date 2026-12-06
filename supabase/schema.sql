-- =====================================================================
--  PROYECTO IOT - EDIFICIO RESIDENCIAL "LOS ÁLAMOS"
--  Base de datos en Supabase (PostgreSQL)
--  Ejecutar completo en:  Supabase > SQL Editor > New query > Run
-- =====================================================================

-- ---------------------------------------------------------------------
-- 1. EXTENSIONES
-- ---------------------------------------------------------------------
create extension if not exists pgcrypto;

-- ---------------------------------------------------------------------
-- 2. TABLAS
-- ---------------------------------------------------------------------

-- Departamentos del edificio (101, 102, 103...)
create table if not exists public.departamentos (
  id          text primary key,
  nombre      text not null,
  piso        int  not null,
  creado_en   timestamptz not null default now()
);

-- Tarjetas / llaveros RFID autorizados
create table if not exists public.tarjetas (
  id                uuid primary key default gen_random_uuid(),
  uid               text not null unique,          -- UID en hexadecimal, sin espacios: "A1B2C3D4"
  nombre            text not null,
  departamento_id   text references public.departamentos(id) on delete set null,
  activo            boolean not null default true,
  acceso_cochera    boolean not null default false,
  creado_en         timestamptz not null default now()
);

-- Dispositivos físicos (ESP32 principal, ESP32-CAM, etc.)
create table if not exists public.dispositivos (
  id               text primary key,               -- "esp32-casa", "esp32-cam"
  nombre           text not null,
  tipo             text not null default 'principal',
  version          text,
  ip_local         text,
  ultima_conexion  timestamptz,
  creado_en        timestamptz not null default now()
);

-- Estado de la iluminación de cada departamento (una fila por depto)
create table if not exists public.iluminacion (
  departamento_id  text primary key references public.departamentos(id) on delete cascade,
  encendido        boolean not null default false,
  origen           text not null default 'manual', -- manual | web | automatizacion | alarma
  actualizado_en   timestamptz not null default now()
);

-- Estado de la puerta principal (una sola fila, id = 1)
create table if not exists public.puerta (
  id            int primary key default 1 check (id = 1),
  abierta       boolean not null default false,
  bloqueada     boolean not null default false,
  actualizado_en timestamptz not null default now()
);

-- Estado de la cochera (una sola fila, id = 1)
create table if not exists public.cochera (
  id            int primary key default 1 check (id = 1),
  abierta       boolean not null default false,
  actualizado_en timestamptz not null default now()
);

-- Estado general del sistema (una sola fila, id = 1)
create table if not exists public.sistema (
  id             int primary key default 1 check (id = 1),
  alarma_armada  boolean not null default true,
  actualizado_en timestamptz not null default now()
);

-- Cola de comandos: la web escribe, el ESP32 los ejecuta y los marca
create table if not exists public.comandos (
  id             bigserial primary key,
  dispositivo_id text not null references public.dispositivos(id) on delete cascade,
  accion         text not null,                  -- luz | abrir_puerta | cochera | silenciar_alarma | todas_luces
  parametros     jsonb not null default '{}'::jsonb,
  estado         text not null default 'pendiente'
                 check (estado in ('pendiente','ejecutado','error')),
  creado_en      timestamptz not null default now(),
  ejecutado_en   timestamptz
);

-- Registro histórico de todo lo que pasa (auditoría)
create table if not exists public.eventos (
  id             bigserial primary key,
  dispositivo_id text,
  tipo           text not null,   -- acceso_permitido | acceso_denegado | puerta_abierta | alerta_intrusion | comando | automatizacion ...
  detalle        text,
  uid            text,
  usuario        text,
  departamento_id text,
  creado_en      timestamptz not null default now()
);

-- Alarmas activas / históricas
create table if not exists public.alarmas (
  id             bigserial primary key,
  dispositivo_id text,
  tipo           text not null default 'intrusion',
  mensaje        text,
  activa         boolean not null default true,
  creada_en      timestamptz not null default now(),
  silenciada_en  timestamptz
);

-- ---------------------------------------------------------------------
-- 3. ÍNDICES
-- ---------------------------------------------------------------------
create index if not exists idx_eventos_creado_en on public.eventos (creado_en desc);
create index if not exists idx_eventos_tipo      on public.eventos (tipo);
create index if not exists idx_comandos_pend     on public.comandos (dispositivo_id, estado, id);
create index if not exists idx_alarmas_activas   on public.alarmas (activa, creada_en desc);

-- ---------------------------------------------------------------------
-- 4. TRIGGERS
-- ---------------------------------------------------------------------

-- Actualiza la marca de tiempo en cada cambio de estado
create or replace function public.tocar_actualizado()
returns trigger language plpgsql as $$
begin
  new.actualizado_en := now();
  return new;
end $$;

drop trigger if exists trg_iluminacion_touch on public.iluminacion;
create trigger trg_iluminacion_touch before update on public.iluminacion
for each row execute function public.tocar_actualizado();

drop trigger if exists trg_puerta_touch on public.puerta;
create trigger trg_puerta_touch before update on public.puerta
for each row execute function public.tocar_actualizado();

drop trigger if exists trg_cochera_touch on public.cochera;
create trigger trg_cochera_touch before update on public.cochera
for each row execute function public.tocar_actualizado();

-- Marca la hora real de ejecución cuando el ESP32 confirma el comando
create or replace function public.marcar_ejecucion()
returns trigger language plpgsql as $$
begin
  if new.estado in ('ejecutado','error') and old.estado = 'pendiente' then
    new.ejecutado_en := now();
  end if;
  return new;
end $$;

drop trigger if exists trg_sistema_touch on public.sistema;
create trigger trg_sistema_touch before update on public.sistema
for each row execute function public.tocar_actualizado();

drop trigger if exists trg_comandos_ejecucion on public.comandos;
create trigger trg_comandos_ejecucion before update on public.comandos
for each row execute function public.marcar_ejecucion();

-- ---------------------------------------------------------------------
-- 5. FUNCIONES RPC (las llama el ESP32)
-- ---------------------------------------------------------------------

-- Latido: el dispositivo avisa que sigue vivo cada 20 s
create or replace function public.latido(p_dispositivo text, p_version text default null, p_ip text default null)
returns void language plpgsql security definer set search_path = public as $$
begin
  update public.dispositivos
     set ultima_conexion = now(),
         version = coalesce(p_version, version),
         ip_local = coalesce(p_ip, ip_local)
   where id = p_dispositivo;
end $$;

-- Cambiar el estado de una luz (lo usa el ESP32 al ejecutar un comando)
create or replace function public.fijar_luz(p_departamento text, p_encendido boolean, p_origen text default 'manual')
returns void language plpgsql security definer set search_path = public as $$
begin
  insert into public.iluminacion (departamento_id, encendido, origen)
  values (p_departamento, p_encendido, p_origen)
  on conflict (departamento_id) do update
     set encendido = excluded.encendido,
         origen = excluded.origen;
end $$;

-- Silenciar una alarma desde la web
create or replace function public.silenciar_alarma(p_id bigint)
returns void language plpgsql security definer set search_path = public as $$
begin
  update public.alarmas
     set activa = false, silenciada_en = now()
   where id = p_id;
end $$;

-- Silenciar todas las alarmas activas (lo usa el ESP32 cuando vence el tiempo)
create or replace function public.silenciar_alarmas()
returns void language plpgsql security definer set search_path = public as $$
begin
  update public.alarmas
     set activa = false, silenciada_en = now()
   where activa = true;
end $$;

grant execute on function public.latido(text, text, text) to authenticated;
grant execute on function public.fijar_luz(text, boolean, text) to authenticated;
grant execute on function public.silenciar_alarma(bigint) to authenticated;
grant execute on function public.silenciar_alarmas() to authenticated;

-- ---------------------------------------------------------------------
-- 6. SEGURIDAD (RLS)
--    El panel web y el ESP32 se autentican con Supabase Auth,
--    por eso todas las políticas aplican al rol "authenticated".
--    El rol "anon" no puede leer ni escribir nada.
-- ---------------------------------------------------------------------
alter table public.departamentos  enable row level security;
alter table public.tarjetas       enable row level security;
alter table public.dispositivos   enable row level security;
alter table public.iluminacion    enable row level security;
alter table public.puerta         enable row level security;
alter table public.cochera        enable row level security;
alter table public.comandos       enable row level security;
alter table public.eventos        enable row level security;
alter table public.alarmas        enable row level security;

do $$
declare t text;
begin
  foreach t in array array['departamentos','tarjetas','dispositivos','iluminacion',
                           'puerta','cochera','sistema','comandos','eventos','alarmas'] loop
    execute format('drop policy if exists "leer_%1$s"  on public.%1$I', t);
    execute format('drop policy if exists "crear_%1$s" on public.%1$I', t);
    execute format('drop policy if exists "edit_%1$s"  on public.%1$I', t);
    execute format('drop policy if exists "borrar_%1$s" on public.%1$I', t);
    execute format('create policy "leer_%1$s"   on public.%1$I for select to authenticated using (true)', t);
    execute format('create policy "crear_%1$s"  on public.%1$I for insert to authenticated with check (true)', t);
    execute format('create policy "edit_%1$s"   on public.%1$I for update to authenticated using (true) with check (true)', t);
    execute format('create policy "borrar_%1$s" on public.%1$I for delete to authenticated using (true)', t);
  end loop;
end $$;

-- ---------------------------------------------------------------------
-- 7. DATOS INICIALES
-- ---------------------------------------------------------------------
insert into public.departamentos (id, nombre, piso) values
  ('101', 'Departamento 101', 1),
  ('102', 'Departamento 102', 2),
  ('103', 'Departamento 103', 3)
on conflict (id) do nothing;

insert into public.dispositivos (id, nombre, tipo, version) values
  ('esp32-casa', 'ESP32 principal', 'principal', '1.0.0'),
  ('esp32-cam',  'Cámara de acceso', 'camara',    '1.0.0')
on conflict (id) do nothing;

insert into public.iluminacion (departamento_id, encendido) values
  ('101', false), ('102', false), ('103', false)
on conflict (departamento_id) do nothing;

insert into public.puerta (id, abierta, bloqueada) values (1, false, false)
on conflict (id) do nothing;

insert into public.cochera (id, abierta) values (1, false)
on conflict (id) do nothing;

insert into public.sistema (id, alarma_armada) values (1, true)
on conflict (id) do nothing;

-- ---------------------------------------------------------------------
-- 8. TIEMPO REAL (Realtime) para que el panel se actualice solo
-- ---------------------------------------------------------------------
do $$
begin
  alter publication supabase_realtime add table public.eventos;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.iluminacion;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.puerta;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.cochera;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.alarmas;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.sistema;
exception when duplicate_object then null;
end $$;
do $$
begin
  alter publication supabase_realtime add table public.dispositivos;
exception when duplicate_object then null;
end $$;

-- ---------------------------------------------------------------------
-- 9. STORAGE: bucket público para la última captura de la cámara
-- ---------------------------------------------------------------------
insert into storage.buckets (id, name, public)
values ('camara', 'camara', true)
on conflict (id) do nothing;

drop policy if exists "camara_subir" on storage.objects;
create policy "camara_subir" on storage.objects
  for insert to authenticated with check (bucket_id = 'camara');

drop policy if exists "camara_actualizar" on storage.objects;
create policy "camara_actualizar" on storage.objects
  for update to authenticated using (bucket_id = 'camara');

drop policy if exists "camara_leer" on storage.objects;
create policy "camara_leer" on storage.objects
  for select to public using (bucket_id = 'camara');

-- =====================================================================
--  FIN DEL SCRIPT
--  Después de ejecutarlo:
--   1) Authentication > Providers > Email: desactiva "Confirm email"
--   2) Authentication > Users > Add user:
--        - panel@casa.local        (para entrar al panel web)
--        - dispositivo@casa.local  (lo usa el ESP32)
--   3) Reemplaza los UID de ejemplo en la tabla "tarjetas" por los
--      UID reales de tus tarjetas (los lee el monitor serie).
-- =====================================================================

-- ---------------------------------------------------------------------
-- 10. TARJETAS DEL PROYECTO (las 3 registradas)
-- ---------------------------------------------------------------------
insert into public.tarjetas (uid, nombre, departamento_id, activo) values
  ('5BA96C06', 'Tarjeta 1', '101', true),
  ('EDB5F006', 'Tarjeta 2', '102', true),
  ('857B6D06', 'Tarjeta 3', '103', true)
on conflict (uid) do nothing;
