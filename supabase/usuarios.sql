-- =====================================================================
--  USUARIOS DEL SISTEMA · EDIFICIO LOS ÁLAMOS
--  Ejecutar en Supabase → SQL Editor (una sola vez)
-- =====================================================================

-- 1) Tabla de perfiles (uno por cada usuario de Authentication)
create table if not exists public.perfiles (
  id        uuid primary key references auth.users(id) on delete cascade,
  nombre    text not null default 'Usuario',
  email     text,
  rol       text not null default 'residente'
            check (rol in ('admin', 'vigilante', 'residente')),
  piso      text check (piso in ('101', '102', '103') or piso is null),
  activo    boolean not null default true,
  creado_en timestamptz not null default now()
);

-- Por si la tabla ya existía sin la columna de piso
alter table public.perfiles add column if not exists piso text
  check (piso in ('101', '102', '103') or piso is null);

alter table public.perfiles enable row level security;

-- 2) ¿El usuario actual es administrador?
--    security definer evita la recursión de las políticas RLS.
create or replace function public.es_admin()
returns boolean
language sql
stable
security definer
set search_path = public
as $$
  select exists (
    select 1
    from public.perfiles p
    where p.id = auth.uid()
      and p.rol = 'admin'
      and p.activo
  );
$$;

-- 3) Crear el perfil automáticamente al registrar un usuario
create or replace function public.crear_perfil()
returns trigger
language plpgsql
security definer
set search_path = public
as $$
begin
  insert into public.perfiles (id, nombre, email, rol)
  values (
    new.id,
    coalesce(new.raw_user_meta_data->>'nombre', split_part(new.email, '@', 1)),
    new.email,
    'residente'
  )
  on conflict (id) do nothing;
  return new;
end;
$$;

drop trigger if exists trg_crear_perfil on auth.users;
create trigger trg_crear_perfil
after insert on auth.users
for each row execute function public.crear_perfil();

-- 4) Políticas
drop policy if exists "perfil_ver" on public.perfiles;
create policy "perfil_ver" on public.perfiles
for select to authenticated
using (id = auth.uid() or public.es_admin());

drop policy if exists "perfil_admin_edita" on public.perfiles;
create policy "perfil_admin_edita" on public.perfiles
for update to authenticated
using (public.es_admin())
with check (public.es_admin());

drop policy if exists "perfil_propio_edita" on public.perfiles;
create policy "perfil_propio_edita" on public.perfiles
for update to authenticated
using (id = auth.uid())
with check (id = auth.uid());

drop policy if exists "perfil_admin_inserta" on public.perfiles;
create policy "perfil_admin_inserta" on public.perfiles
for insert to authenticated
with check (public.es_admin());

-- 5) Crear perfiles para los usuarios que ya existen
insert into public.perfiles (id, nombre, email, rol)
select id,
       coalesce(raw_user_meta_data->>'nombre', split_part(email, '@', 1)),
       email,
       'residente'
from auth.users
on conflict (id) do nothing;

-- 6) Convertir en administrador a la cuenta del panel
update public.perfiles
set rol = 'admin', activo = true, piso = null
where email in ('admin@edificio-iot.com', 'panel@casa.local');

-- 7) Comprobar
select nombre, email, rol, piso, activo
from public.perfiles
order by creado_en;
